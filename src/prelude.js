// SPDX-License-Identifier: MIT
// The browser environment a page sees, built on the native functions (browser.cpp) and the native node
// prototype (dom.cpp). Evaluated once per document as a function of `native`, so nothing of it is
// reachable from the page except what it installs on the global object. Returns the hooks the C++
// side calls: init, proto, fire, ready.
(function (native) {
  'use strict';
  const G = globalThis;
  const define = (o, name, get, set) =>
    Object.defineProperty(o, name, { get, set, configurable: true, enumerable: true });
  const value = (o, name, v) =>
    Object.defineProperty(o, name, { value: v, configurable: true, writable: true, enumerable: false });
  // Lists of the engine's own keeping, which it adds to and takes from: arrays that `instanceof NodeList` recognises
  const LIST = Symbol('lwv.list');
  const arrOf = (arr) => {
    value(arr, 'item', (i) => (i >= 0 && i < arr.length ? arr[i] : null));
    value(arr, LIST, true);
    return arr;
  };
  // NodeList and HTMLCollection: no arrays (scripts ask), read natively. A live one is made again from make() when
  // the page's nodes have changed since.
  const listProtos = {};
  for (const [name, up] of [['NodeList'], ['RadioNodeList', 'NodeList'], ['HTMLCollection'], ['HTMLFormControlsCollection', 'HTMLCollection']]) {
    const C = function () { throw new TypeError('Illegal constructor'); }, p = C.prototype = listProtos[name] = Object.create(up ? listProtos[up] : Object.prototype);
    Object.defineProperty(C, 'name', { value: name });
    value(p, 'constructor', C);
    value(p, LIST, name);
    Object.defineProperty(p, Symbol.toStringTag, { value: name, configurable: true });
    if (!up) {
      const own = (k, v) => Object.defineProperty(p, k, { value: v, enumerable: true, configurable: true, writable: true });
      if (name === 'NodeList') for (const k of ['entries', 'keys', 'values', 'forEach']) own(k, Array.prototype[k]);
      Object.defineProperty(p, 'length', { get: native.listLength, enumerable: true, configurable: true });
      own('item', function item(i) { return this[i >>> 0] ?? null; });
      value(p, Symbol.iterator, Array.prototype[Symbol.iterator]);
      if (name !== 'NodeList') {
        own('namedItem', function namedItem(n) {
          n = String(n);
          if (n) for (let i = 0; i < this.length; i++) if (this[i].id === n || this[i].getAttribute('name') === n) return this[i];
          return null;
        });
      }
    }
    Object.defineProperty(C, Symbol.hasInstance, { value: (o) => !!o && typeof o === 'object' && (Object.prototype.isPrototypeOf.call(p, o) || (Object.hasOwn(o, LIST) && o[LIST] === true)) });
    value(G, name, C);
  }
  const listOf = (arr, kind = 'NodeList') => native.list(listProtos[kind], kind !== 'NodeList', arr);
  const liveOf = (make, kind = 'HTMLCollection') => native.list(listProtos[kind], kind !== 'NodeList', undefined, make);
  const toStr = (v) => (v === undefined || v === null ? '' : String(v));

  // --- events ----------------------------------------------------------------------------------
  const listeners = new WeakMap();
  // Events the engine itself sends are trusted; those a page's script makes and dispatches, click() among
  // them, are not. The page can neither set nor redefine it.
  const trustedEvents = new WeakSet();
  const isTrusted = { get: Object.getOwnPropertyDescriptor({ get isTrusted() { return trustedEvents.has(this); } }, 'isTrusted').get, enumerable: true, configurable: false };
  // An event's members are read through its class, as in browsers: what they say is kept here.
  const eventStates = new WeakMap();
  const of = (e) => { const s = eventStates.get(e); if (!s) throw new TypeError('Illegal invocation'); return s; };
  const eventFields = (C, names) => {
    for (const k of names) {
      const get = Object.getOwnPropertyDescriptor({ get [k]() { return of(this)[k]; } }, k).get;
      Object.defineProperty(C.prototype, k, { get, set: undefined, enumerable: true, configurable: true });
    }
  };
  class Event {
    constructor(type, init) {
      if (!arguments.length) throw new TypeError(`Failed to construct '${new.target.name}': 1 argument required, but only 0 present.`);
      init = init || {};
      eventStates.set(this, { type: String(type), bubbles: !!init.bubbles, cancelable: !!init.cancelable, composed: !!init.composed,
        defaultPrevented: false, target: null, currentTarget: null, eventPhase: 0, timeStamp: native.now(), stop: false, stopNow: false, path: [] });
      Object.defineProperty(this, 'isTrusted', isTrusted);
    }
    preventDefault() { const s = of(this); if (s.cancelable && !s.passive) s.defaultPrevented = true; }
    stopPropagation() { of(this).stop = true; }
    stopImmediatePropagation() { const s = of(this); s.stop = s.stopNow = true; }
    composedPath() {
      const { path, currentTarget: at } = of(this);
      if (!at) return [];
      if (!shadows || !path.some((n) => n instanceof Node && shadowInfo.get(n)?.mode === 'closed')) return path.slice();
      return path.filter((n) => {  // what is in a closed shadow tree is told only there
        for (let r = n instanceof Node && treeRoot(n), info; r && (info = shadowInfo.get(r)); r = treeRoot(info.host)) if (info.mode === 'closed' && !(at instanceof Node && holds(r, at))) return false;
        return true;
      });
    }
    initEvent(type, bubbles, cancelable) {
      const s = of(this);
      if (s.eventPhase) return;
      s.type = String(type); s.bubbles = !!bubbles; s.cancelable = !!cancelable; s.defaultPrevented = s.stop = s.stopNow = false;
    }
    get returnValue() { return !of(this).defaultPrevented; }
    set returnValue(v) { if (!v) this.preventDefault(); }
    get cancelBubble() { return of(this).stop; }
    set cancelBubble(v) { if (v) of(this).stop = true; }
    get srcElement() { return of(this).target; }
  }
  eventFields(Event, ['type', 'target', 'currentTarget', 'eventPhase', 'bubbles', 'cancelable', 'defaultPrevented', 'composed', 'timeStamp']);
  for (const [k, v] of [['NONE', 0], ['CAPTURING_PHASE', 1], ['AT_TARGET', 2], ['BUBBLING_PHASE', 3]]) {
    for (const o of [Event, Event.prototype]) Object.defineProperty(o, k, { value: v, enumerable: true });
  }
  class CustomEvent extends Event {
    constructor(type, init) { super(...arguments); of(this).detail = init && init.detail !== undefined ? init.detail : null; }
    initCustomEvent(type, b, c, detail) { this.initEvent(type, b, c); of(this).detail = detail; }
  }
  eventFields(CustomEvent, ['detail']);
  class MessageEvent extends Event {
    constructor(type, init) {
      super(...arguments);
      const i = init || {};
      Object.assign(of(this), { data: i.data === undefined ? null : i.data, origin: i.origin === undefined ? '' : String(i.origin), source: i.source || null,
        ports: Object.freeze([...(i.ports || [])]), lastEventId: i.lastEventId === undefined ? '' : String(i.lastEventId) });
    }
    initMessageEvent(type, b, c, data = null, origin = '', lastEventId = '', source = null, ports = []) {
      this.initEvent(type, b, c);
      Object.assign(of(this), { data, origin, lastEventId, source, ports });
    }
  }
  eventFields(MessageEvent, ['data', 'origin', 'lastEventId', 'source', 'ports']);
  class ProgressEvent extends Event {
    constructor(type, init) { super(...arguments); const i = init || {}; Object.assign(of(this), { loaded: i.loaded || 0, total: i.total || 0, lengthComputable: !!i.lengthComputable }); }
  }
  eventFields(ProgressEvent, ['lengthComputable', 'loaded', 'total']);
  class ErrorEvent extends Event {
    constructor(type, init) {
      super(...arguments);
      const i = init || {};
      Object.assign(of(this), { message: i.message || '', error: i.error === undefined ? null : i.error, filename: i.filename || '', lineno: i.lineno || 0, colno: i.colno || 0 });
    }
  }
  eventFields(ErrorEvent, ['message', 'filename', 'lineno', 'colno', 'error']);
  class UIEvent extends Event {
    constructor(type, init) { super(...arguments); const i = init || {}; Object.assign(of(this), { view: i.view || null, detail: i.detail || 0, which: i.which || 0 }); }
    initUIEvent(type, b, c, view, detail) { this.initEvent(type, b, c); Object.assign(of(this), { view: view || null, detail: detail || 0 }); }
  }
  eventFields(UIEvent, ['view', 'detail', 'which']);
  const modifiers = ['ctrlKey', 'shiftKey', 'altKey', 'metaKey'];
  const modifierState = (s, k) => !!{ Control: s.ctrlKey, Shift: s.shiftKey, Alt: s.altKey, Meta: s.metaKey }[k];
  const mouseFields = ['screenX', 'screenY', 'clientX', 'clientY', 'pageX', 'pageY', 'offsetX', 'offsetY', 'movementX', 'movementY', 'button', 'buttons'];
  class MouseEvent extends UIEvent {
    constructor(type, init) {
      super(...arguments);
      const i = init || {}, s = of(this);
      for (const k of mouseFields) s[k] = i[k] || 0;
      if (i.pageX === undefined) s.pageX = s.clientX + (G.scrollX || 0);
      if (i.pageY === undefined) s.pageY = s.clientY + (G.scrollY || 0);
      for (const k of modifiers) s[k] = !!i[k];
      s.relatedTarget = i.relatedTarget || null;
      s.which = s.button + 1;
    }
    get x() { return of(this).clientX; }
    get y() { return of(this).clientY; }
    getModifierState(k) { return modifierState(of(this), k); }
  }
  eventFields(MouseEvent, [...mouseFields, ...modifiers, 'relatedTarget']);
  class KeyboardEvent extends UIEvent {
    constructor(type, init) {
      super(...arguments);
      const i = init || {}, s = of(this);
      Object.assign(s, { key: i.key || '', code: i.code || '', location: i.location || 0, repeat: !!i.repeat, isComposing: !!i.isComposing, charCode: i.charCode || 0, keyCode: i.keyCode || 0 });
      for (const k of modifiers) s[k] = !!i[k];
      s.which = s.keyCode || s.charCode;
    }
    getModifierState(k) { return modifierState(of(this), k); }
  }
  eventFields(KeyboardEvent, ['key', 'code', 'location', 'repeat', 'isComposing', 'charCode', 'keyCode', ...modifiers]);
  for (const [k, v] of [['STANDARD', 0], ['LEFT', 1], ['RIGHT', 2], ['NUMPAD', 3]]) {
    for (const o of [KeyboardEvent, KeyboardEvent.prototype]) Object.defineProperty(o, 'DOM_KEY_LOCATION_' + k, { value: v, enumerable: true });
  }

  const windowViews = !native.isWorker;  // another frame's window is called through a view of it (windowProxy)
  class EventTarget {
    addEventListener(type, cb, opts) {
      if (this == null) return G.addEventListener(type, cb, opts);  // a bare call means the window
      if (type === 'wheel') native.wheelListened();
      if (!cb) return;
      const self = windowViews ? native.realWindow(this) : this;
      const capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
      const once = !!(opts && typeof opts === 'object' && opts.once);
      const passive = !!(opts && typeof opts === 'object' && opts.passive);
      let map = listeners.get(self);
      if (!map) listeners.set(self, (map = new Map()));
      let list = map.get(type);
      if (!list) map.set(type, (list = []));
      if (!list.some((l) => l.cb === cb && l.capture === capture)) list.push({ cb, capture, once, passive, removed: false });
      if (opts && typeof opts === 'object' && opts.signal) {
        opts.signal.addEventListener('abort', () => this.removeEventListener(type, cb, opts));
      }
    }
    removeEventListener(type, cb, opts) {
      if (this == null) return G.removeEventListener(type, cb, opts);
      const capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
      const list = listeners.get(windowViews ? native.realWindow(this) : this)?.get(type);
      if (!list) return;
      const i = list.findIndex((l) => l.cb === cb && l.capture === capture);
      if (i >= 0) list.splice(i, 1)[0].removed = true;
    }
    dispatchEvent(event) { return dispatch(this == null ? G : windowViews ? native.realWindow(this) : this, event, false); }
  }

  let currentEvent;  // window.event: the one being handled
  function invoke(target, event, capturePhase) {
    const list = listeners.get(target)?.get(event.type), state = of(event);
    state.currentTarget = target;
    const outer = currentEvent;
    currentEvent = shadows && target instanceof Node && shadowInfo.has(treeRoot(target)) ? undefined : event;  // not told inside a shadow tree
    if (list) {
      for (const l of list.slice()) {
        if (state.stopNow) break;
        if (l.removed || (capturePhase !== null && l.capture !== capturePhase)) continue;
        if (l.once) { list.splice(list.indexOf(l), 1); l.removed = true; }
        state.passive = l.passive;
        try {
          if (typeof l.cb === 'function') l.cb.call(target, event);
          else if (l.cb && typeof l.cb.handleEvent === 'function') l.cb.handleEvent(event);
        } catch (e) { reportError(e); }
        state.passive = false;
      }
    }
    if (capturePhase !== true && !state.stopNow) {
      const handler = inlineHandler(target, 'on' + state.type);
      if (typeof handler === 'function') {
        try {
          const r = handler.call(target, event);
          if (r === false) event.preventDefault();
        } catch (e) { reportError(e); }
      }
    }
    currentEvent = outer;
  }

  // on<type> as a property, or as an attribute in the markup (onload="...")
  const compiled = new WeakMap();
  const handlers = new WeakMap();  // those of interfaces made with handlerFields: object -> { onname: function }
  const handlerFields = (C, names, then) => {
    for (const k of names) {
      const { get, set } = Object.getOwnPropertyDescriptor({
        get [k]() { return handlers.get(this)?.[k] ?? null; },
        set [k](v) {
          let set = handlers.get(this);
          if (!set) handlers.set(this, (set = {}));
          set[k] = typeof v === 'function' || (v !== null && typeof v === 'object') ? v : null;
          if (then) then(this, k);
        },
      }, k);
      Object.defineProperty(C.prototype, k, { get, set, enumerable: true, configurable: true });
    }
  };
  function inlineHandler(target, name) {
    const prop = Object.prototype.hasOwnProperty.call(target, name) ? target[name] : undefined;
    if (typeof prop === 'function') return prop;
    const set = handlers.get(target);
    if (set && typeof set[name] === 'function') return set[name];
    if (set && set[name] && set[name].not === target.getAttribute(name)) return null;  // set to null: not the markup's either
    let attr = false;  // objects made from Element.prototype that are not nodes have no attributes
    try { attr = target instanceof Element && target.hasAttribute(name); } catch (e) {}
    if (attr) {
      let byName = compiled.get(target);
      if (!byName) compiled.set(target, (byName = {}));
      const src = target.getAttribute(name);
      if (!byName[name] || byName[name].src !== src) {
        try { byName[name] = { src, fn: new Function('event', src) }; } catch (e) { reportError(e); return null; }
      }
      return byName[name].fn;
    }
    return null;
  }

  // Shadow trees, once there are any: the top of a node's tree, whether that tree holds at (or what holds it does),
  // and the slot a node is in.
  let shadows = false;
  const treeRoot = (n) => { while (n.parentNode) n = n.parentNode; return n; };
  const holds = (root, at) => { for (;;) { const r = treeRoot(at); if (r === root) return true; const info = shadowInfo.get(r); if (!info) return false; at = info.host; } };
  const retarget = (n, at) => { for (;;) { const r = treeRoot(n), info = shadowInfo.get(r); if (!info || (at instanceof Node && holds(r, at))) return n; n = info.host; } };
  const slotOf = (n) => {
    const root = n.parentNode && shadowOf.get(n.parentNode);
    if (!root || (n.nodeType !== 1 && n.nodeType !== 3)) return null;
    const name = n.nodeType === 1 ? n.getAttribute('slot') || '' : '';
    for (const s of root.querySelectorAll('slot')) if ((s.getAttribute('name') || '') === name) return s;
    return null;
  };

  function dispatch(target, event, trusted = true) {
    if (!(event instanceof Event)) throw new TypeError('dispatchEvent: not an Event');
    if (trusted) trustedEvents.add(event); else trustedEvents.delete(event);
    const state = of(event);
    state.target = target;
    const path = [], node = target instanceof Node;
    if (node) {
      const own = shadows ? treeRoot(target) : null;  // out of its shadow tree only for composed events, on to the host
      for (let n = target;;) {
        const info = shadows ? shadowInfo.get(n) : undefined;
        n = info ? (event.composed || n !== own ? info.host : null) : (shadows && slotOf(n)) || n.parentNode;
        if (!n) break;
        path.push(n);
      }
      const top = path.length ? path[path.length - 1] : target;
      if (top.nodeType === 9 && event.type !== 'load') path.push(G);
    }
    state.path = [target, ...path];
    // What each of them is told is the target: outside a shadow tree, its host.
    const seen = node && shadows ? path.map((at) => retarget(target, at)) : null;
    const tell = (k, capture) => {
      const at = seen ? seen[k] === path[k] : false;
      if (!capture && !at && !event.bubbles) return;
      state.eventPhase = at ? 2 : capture ? 1 : 3;
      if (seen) state.target = seen[k];
      invoke(path[k], event, capture);
    };
    for (let k = path.length - 1; k >= 0 && !state.stop; k--) tell(k, true);
    state.target = target;
    if (!state.stop) { state.eventPhase = 2; invoke(target, event, null); }
    for (let k = 0; k < path.length && !state.stop; k++) tell(k, false);
    if (node && shadows) { const last = path.length ? seen[seen.length - 1] : target; state.target = shadowInfo.has(treeRoot(last)) ? null : last; }  // what is in a shadow tree is not told on
    state.eventPhase = 0;
    state.currentTarget = null;
    return !event.defaultPrevented;
  }

  // An uncaught error, as browsers report it: an "error" ErrorEvent at the window (listeners, then
  // onerror(message, source, line, column, error)). Not again for errors its own handlers throw.
  let reporting = false;
  function windowError(e) {
    if (reporting) return;
    reporting = true;
    try {
      const message = 'Uncaught ' + String(e && e.message !== undefined ? `${e.name || 'Error'}: ${e.message}` : e);
      const m = e && typeof e.stack === 'string' ? /\(?([^\s()]+):(\d+):(\d+)\)?/.exec(e.stack) : null;
      const ev = new ErrorEvent('error', { message, error: e, filename: m ? m[1] : '', lineno: m ? +m[2] : 0, colno: m ? +m[3] : 0, cancelable: true });
      of(ev).target = G;
      trustedEvents.add(ev);
      const list = listeners.get(G)?.get('error');
      if (list) for (const l of list.slice()) { try { typeof l.cb === 'function' ? l.cb.call(G, ev) : l.cb.handleEvent(ev); } catch (_) { /* ignore */ } }
      if (typeof G.onerror === 'function') G.onerror(message, ev.filename, ev.lineno, ev.colno, e);
    } catch (_) { /* ignore */ } finally { reporting = false; }
  }
  function reportError(e) {
    try { native.log('error', (e && e.stack) ? `${e}\n${e.stack}` : String(e)); } catch (_) { /* ignore */ }
    windowError(e);
  }

  // --- the DOM ---------------------------------------------------------------------------------
  const nodeProto = native.nodeProto;
  Object.setPrototypeOf(nodeProto, EventTarget.prototype);
  function illegal() { throw new TypeError('Illegal constructor'); }
  // TimeRanges: players check `buffered instanceof TimeRanges`.
  function TimeRanges() { illegal(); }
  const timeRangesOf = (list) => {
    const r = Object.create(TimeRanges.prototype);
    Object.defineProperty(r, '_list', { value: list });
    return r;
  };
  Object.defineProperty(TimeRanges.prototype, 'length', { get() { return this._list.length; }, configurable: true });
  const rangeAt = (r, i) => {
    if (!(i >= 0 && i < r._list.length)) throw new DOMException('Index ' + i + ' is out of range', 'IndexSizeError');
    return r._list[i];
  };
  TimeRanges.prototype.start = function (i) { return rangeAt(this, i)[0]; };
  TimeRanges.prototype.end = function (i) { return rangeAt(this, i)[1]; };
  function iface(name, proto, make) {  // make: what `new` gives, for those a script can construct
    const C = make ? function (...args) { if (!new.target) illegal(); const n = make(...args); if (new.target !== C) Object.setPrototypeOf(n, new.target.prototype); return n; } : function () { illegal(); };
    Object.defineProperty(C, 'name', { value: name });
    C.prototype = proto;
    value(proto, 'constructor', C);
    Object.defineProperty(proto, Symbol.toStringTag, { value: name, configurable: true });
    G[name] = C;
    return C;
  }
  const Node = iface('Node', nodeProto);
  Object.assign(Node, { ELEMENT_NODE: 1, ATTRIBUTE_NODE: 2, TEXT_NODE: 3, CDATA_SECTION_NODE: 4, COMMENT_NODE: 8,
    DOCUMENT_NODE: 9, DOCUMENT_TYPE_NODE: 10, DOCUMENT_FRAGMENT_NODE: 11,
    DOCUMENT_POSITION_DISCONNECTED: 1, DOCUMENT_POSITION_PRECEDING: 2, DOCUMENT_POSITION_FOLLOWING: 4,
    DOCUMENT_POSITION_CONTAINS: 8, DOCUMENT_POSITION_CONTAINED_BY: 16 });
  const sub = (name, parent, make) => iface(name, Object.create(parent.prototype), make);
  const CharacterData = sub('CharacterData', Node);
  const Text = sub('Text', CharacterData, (data = '') => document.createTextNode(data));
  const Comment = sub('Comment', CharacterData, (data = '') => document.createComment(data));
  sub('CDATASection', Text);
  sub('ProcessingInstruction', CharacterData);
  const DocumentType = sub('DocumentType', Node);
  const DocumentFragment = sub('DocumentFragment', Node, () => document.createDocumentFragment());
  const Document = sub('Document', Node, () => detachedDocument('', 'application/xml'));
  const HTMLDocument = sub('HTMLDocument', Document);
  const Element = sub('Element', Node);
  const HTMLElement = sub('HTMLElement', Element);
  const ShadowRoot = sub('ShadowRoot', DocumentFragment);

  define(Node.prototype, 'childNodes', function () { return liveOf(() => this._childNodes, 'NodeList'); });
  define(Node.prototype, 'children', function () { return liveOf(() => this._children); });
  define(Node.prototype, 'childElementCount', function () { return this._children.length; });
  value(Node.prototype, 'hasChildNodes', function () { return this.firstChild !== null; });
  // Selectors lexbor parses but cannot match are written as ones it can: :focus-within as the element
  // or a descendant focused, :scope as the element asked (by a marker attribute), :lang() by the lang
  // attribute; states the engine never has (:visited, :fullscreen, ...) match nothing. Pages test
  // for these, and one exception stops their script.
  const NONE = ':not(*)';
  // What is open above the page, the last on top: { el, modal, auto, from (what had the focus) }.
  const layers = [];
  const fixSelector = (sel, scoped) => {
    let t = String(sel);
    if (!/:(?:focus|focus-within|focus-visible|scope|lang|dir|target|visited|invalid|valid|fullscreen|modal|popover-open|defined|host|user-invalid|user-valid|picture-in-picture|playing|paused)\b/.test(t)) return t;
    return t.replace(/:focus-within\b/g, ':is([lwv-focus], :has([lwv-focus]))')
      .replace(/:focus(?:-visible)?(?![\w-])/g, '[lwv-focus]')
      .replace(/:scope\b/g, scoped ? '[lwv-scope]' : ':root')
      .replace(/:lang\(\s*["']?([\w-]+)["']?\s*\)/g, (m, l) => `:is([lang|="${l}"], [lang|="${l}"] *)`)
      .replace(/:dir\(\s*rtl\s*\)/g, ':is([dir=rtl], [dir=rtl] *)').replace(/:dir\(\s*ltr\s*\)/g, ':not([dir=rtl], [dir=rtl] *)')
      .replace(/:defined\b/g, ':not(lwv-none)').replace(/:(?:host|target|visited|invalid|valid|fullscreen|user-invalid|user-valid|picture-in-picture|playing|paused)\b(\([^)]*\))?/g, NONE)
      .replace(/:popover-open\b/g, '[lwv-layer]').replace(/:modal\b/g, '[lwv-layer=modal]');
  };
  for (const name of ['querySelector', '_querySelectorAll', 'matches', 'closest']) {
    const original = Node.prototype[name];
    value(Node.prototype, name, function (sel) {
      const fixed = fixSelector(sel, this.nodeType === 1);
      if (fixed === sel) return original.call(this, sel);
      // markers for the query's length: the element asked (:scope) and the focused one (:focus)
      const marked = this.nodeType === 1 && fixed.includes('[lwv-scope]') && !this.hasAttribute('lwv-scope');
      const doc = this.nodeType === 9 ? this : this.ownerDocument;
      const active = fixed.includes('[lwv-focus]') && doc ? doc.activeElement : null;
      const focusMark = active && active.nodeType === 1 && active !== doc.body && !active.hasAttribute('lwv-focus');
      if (marked) this.setAttribute('lwv-scope', '');
      if (focusMark) active.setAttribute('lwv-focus', '');
      const above = fixed.includes('[lwv-layer') ? layers.slice() : [];
      for (const l of above) l.el.setAttribute('lwv-layer', l.modal ? 'modal' : 'popover');
      try { return original.call(this, fixed); } finally {
        if (marked) this.removeAttribute('lwv-scope');
        if (focusMark) active.removeAttribute('lwv-focus');
        for (const l of above) l.el.removeAttribute('lwv-layer');
      }
    });
  }
  value(Node.prototype, 'querySelectorAll', function (s) { return listOf(this._querySelectorAll(s)); });
  value(Node.prototype, 'getElementsByTagName', function (s) { s = String(s); return liveOf(() => this._getElementsByTagName(s)); });
  value(Node.prototype, 'getElementsByClassName', function (s) { s = String(s); return liveOf(() => this._getElementsByClassName(s)); });
  value(Node.prototype, 'isEqualNode', function (o) { return !!o && this.outerHTML === o.outerHTML; });
  const toNode = (doc, n) => (n instanceof Node ? n : doc.createTextNode(String(n)));
  const fragmentOf = (self, nodes) => {
    const doc = self.ownerDocument || self;
    const frag = doc.createDocumentFragment();
    for (const n of nodes) frag.appendChild(toNode(doc, n));
    return frag;
  };
  for (const C of [Element, DocumentFragment, Document]) {
    value(C.prototype, 'append', function (...n) { this.appendChild(fragmentOf(this, n)); });
    value(C.prototype, 'prepend', function (...n) { this.insertBefore(fragmentOf(this, n), this.firstChild); });
    value(C.prototype, 'replaceChildren', function (...n) { while (this.firstChild) this.removeChild(this.firstChild); this.append(...n); });
  }
  for (const C of [Element, CharacterData, DocumentType]) {
    value(C.prototype, 'before', function (...n) { if (this.parentNode) this.parentNode.insertBefore(fragmentOf(this, n), this); });
    value(C.prototype, 'after', function (...n) { if (this.parentNode) this.parentNode.insertBefore(fragmentOf(this, n), this.nextSibling); });
    value(C.prototype, 'replaceWith', function (...n) { if (this.parentNode) { this.parentNode.insertBefore(fragmentOf(this, n), this); this.remove(); } });
  }
  define(CharacterData.prototype, 'length', function () { return this.data.length; });
  define(Text.prototype, 'wholeText', function () { return this.data; });

  // Element: attributes reflected as properties.
  const E = Element.prototype;
  const reflect = (proto, prop, name = prop.toLowerCase(), kind = 'string') => {
    define(proto, prop, function () {
      const v = this.getAttribute(name);
      if (kind === 'bool') return v !== null;
      if (kind === 'url') return v === null ? '' : (native.resolve(v) || v);
      if (kind === 'int') { const n = parseInt(v, 10); return isNaN(n) ? 0 : n; }
      return v === null ? '' : v;
    }, function (x) {
      if (kind === 'bool') { if (x) this.setAttribute(name, ''); else this.removeAttribute(name); } else this.setAttribute(name, toStr(x));
    });
  };
  reflect(E, 'id');
  reflect(E, 'className', 'class');
  reflect(E, 'slot');
  // The text as it is seen: not what is hidden, blocks on lines of their own, white space as one space.
  const seenText = (root) => {
    const styleOf = (el) => { const s = G.getComputedStyle(el); return [s.display, s.visibility, s.whiteSpace, s.textTransform]; };
    if (!root.isConnected || styleOf(root)[0] === 'none') return root.textContent;
    let out = '', breaks = 0, space = false;  // line breaks and a space due before what comes next
    const put = (t) => { if (breaks) { if (out) out += '\n'.repeat(breaks); breaks = 0; space = false; } if (space) { if (out && !out.endsWith('\n')) out += ' '; space = false; } out += t; };
    const need = (n) => { breaks = Math.max(breaks, n); };
    const walk = (node, [, visibility, white, change]) => {
      for (let n = node.firstChild; n; n = n.nextSibling) {
        if (n.nodeType === 3) {
          let t = n.data;
          if (visibility !== 'visible' && visibility) continue;
          if (change === 'uppercase') t = t.toUpperCase(); else if (change === 'lowercase') t = t.toLowerCase();
          if (/^(pre|break-spaces)/.test(white)) { if (t) put(t); continue; }
          const parts = t.split(white === 'pre-line' ? /[ \t\r]+/ : /[ \t\r\n\f]+/);
          parts.forEach((p, i) => { if (i) space = true; if (p) put(p); });
          continue;
        }
        if (n.nodeType !== 1) continue;
        const tag = n.localName;
        if (tag === 'br') { put(''); out += '\n'; space = false; continue; }
        if (/^(script|style|template|noscript|textarea|select|video|audio|canvas|iframe|object|svg|head|title)$/.test(tag)) continue;
        const s = styleOf(n), d = s[0];
        if (d === 'none') continue;
        const cell = d === 'table-cell', block = !/^(inline|contents|ruby)/.test(d) && !cell;
        const around = tag === 'p' ? 2 : 1;
        if (block) need(around);
        walk(n, s);
        if (block) need(around);
        if (cell && n.nextElementSibling) { put(''); out += '\t'; space = false; }
      }
    };
    walk(root, styleOf(root));
    return out;
  };
  define(E, 'innerText', function () { return seenText(this); }, function (v) { this.textContent = toStr(v); });
  define(E, 'outerText', function () { return this.textContent; });
  define(E, 'attributes', function () {
    const list = this.getAttributeNames().map((name) => ({ name, localName: name, value: this.getAttribute(name), nodeName: name, specified: true }));
    for (const a of list) list[a.name] = a;
    value(list, 'getNamedItem', (n) => list.find((a) => a.name === String(n).toLowerCase()) || null);
    return arrOf(list);
  });
  value(E, 'getAttributeNode', function (n) { return this.hasAttribute(n) ? { name: n, localName: n, nodeName: n, value: this.getAttribute(n), specified: true, ownerElement: this } : null; });
  // attribute nodes are plain records here: these take one by its name (React's hydration removes them so)
  value(E, 'removeAttributeNode', function (a) {
    if (!a || !this.hasAttribute(a.name)) throw new DOMException('the attribute is not on this element', 'NotFoundError');
    this.removeAttribute(a.name);
    return a;
  });
  value(E, 'setAttributeNode', function (a) { const old = this.getAttributeNode(a.name); this.setAttribute(a.name, a.value); return old; });
  value(E, 'setAttributeNodeNS', function (a) { return this.setAttributeNode(a); });
  value(E, 'toggleAttribute', function (n, force) {
    const on = force === undefined ? !this.hasAttribute(n) : !!force;
    if (on) { if (!this.hasAttribute(n)) this.setAttribute(n, ''); } else this.removeAttribute(n);
    return on;
  });
  const inSpace = (ns, n) => (ns === 'http://www.w3.org/1999/xlink' ? 'xlink:' : ns === 'http://www.w3.org/XML/1998/namespace' ? 'xml:' : '') + n;
  value(E, 'getAttributeNS', function (ns, n) { return this.getAttribute(inSpace(ns, n)); });
  value(E, 'setAttributeNS', function (ns, n, v) { n = String(n); this.setAttribute(ns && !n.includes(':') ? inSpace(ns, n) : n, v); });
  value(E, 'hasAttributeNS', function (ns, n) { return this.hasAttribute(inSpace(ns, n)); });
  value(E, 'removeAttributeNS', function (ns, n) { this.removeAttribute(inSpace(ns, n)); });
  value(E, 'hasAttributes', function () { return this.getAttributeNames().length > 0; });
  value(E, 'insertAdjacentElement', function (where, el) {
    switch (String(where).toLowerCase()) {
      case 'beforebegin': return this.parentNode ? this.parentNode.insertBefore(el, this) : null;
      case 'afterbegin': return this.insertBefore(el, this.firstChild);
      case 'beforeend': return this.appendChild(el);
      case 'afterend': return this.parentNode ? this.parentNode.insertBefore(el, this.nextSibling) : null;
      default: throw new SyntaxError('insertAdjacentElement');
    }
  });
  value(E, 'insertAdjacentText', function (where, t) { this.insertAdjacentElement(where, this.ownerDocument.createTextNode(t)); });
  value(E, 'webkitMatchesSelector', E.matches);
  // classList
  class DOMTokenList {
    constructor(el, attr) { this._el = el; this._attr = attr; }
    _get() { return toStr(this._el.getAttribute(this._attr)).split(/\s+/).filter(Boolean); }
    _set(list) { this._el.setAttribute(this._attr, list.join(' ')); }
    get length() { return this._get().length; }
    get value() { return toStr(this._el.getAttribute(this._attr)); }
    item(i) { return this._get()[i] ?? null; }
    contains(t) { return this._get().includes(String(t)); }
    add(...t) { const l = this._get(); for (const x of t) if (!l.includes(String(x))) l.push(String(x)); this._set(l); }
    remove(...t) { this._set(this._get().filter((x) => !t.map(String).includes(x))); }
    toggle(t, force) { const has = this.contains(t); const on = force === undefined ? !has : !!force; if (on && !has) this.add(t); if (!on && has) this.remove(t); return on; }
    replace(a, b) { const l = this._get(); const i = l.indexOf(String(a)); if (i < 0) return false; l[i] = String(b); this._set(l); return true; }
    forEach(cb, self) { this._get().forEach((v, i) => cb.call(self, v, i, this)); }
    toString() { return this.value; }
    [Symbol.iterator]() { return this._get()[Symbol.iterator](); }
  }
  G.DOMTokenList = DOMTokenList;
  define(E, 'classList', function () { return new DOMTokenList(this, 'class'); }, function (v) { this.className = v; });
  // dataset
  define(E, 'dataset', function () {
    const el = this;
    const attr = (k) => 'data-' + String(k).replace(/[A-Z]/g, (c) => '-' + c.toLowerCase());
    return new Proxy({}, {
      get: (_, k) => (typeof k === 'string' && el.hasAttribute(attr(k)) ? el.getAttribute(attr(k)) : undefined),
      set: (_, k, v) => { el.setAttribute(attr(k), toStr(v)); return true; },
      has: (_, k) => el.hasAttribute(attr(k)),
      deleteProperty: (_, k) => { el.removeAttribute(attr(k)); return true; },
      ownKeys: () => el.getAttributeNames().filter((n) => n.startsWith('data-')).map((n) => n.slice(5).replace(/-([a-z])/g, (_, c) => c.toUpperCase())),
      getOwnPropertyDescriptor: (_, k) => (el.hasAttribute(attr(k)) ? { value: el.getAttribute(attr(k)), enumerable: true, configurable: true, writable: true } : undefined),
    });
  });
  // style: a declaration kept as the style attribute
  class CSSStyleDeclaration {
    constructor(el) { this._el = el; }
  }
  const cssName = (p) => String(p).startsWith('--') ? String(p) : p === 'cssFloat' ? 'float' : String(p).replace(/^webkit(?=[A-Z])/, 'Webkit').replace(/[A-Z]/g, (c) => '-' + c.toLowerCase());
  const cssProperties = new Set((
    'align-content align-items align-self animation animation-delay animation-direction animation-duration animation-fill-mode animation-iteration-count ' +
    'animation-name animation-play-state animation-timing-function appearance aspect-ratio backface-visibility background background-attachment background-clip background-color background-image background-origin ' +
    'background-position background-repeat background-size border border-bottom border-bottom-color border-bottom-left-radius border-bottom-right-radius ' +
    'border-bottom-style border-bottom-width border-collapse border-color border-left border-left-color border-left-style border-left-width border-radius ' +
    'border-right border-right-color border-right-style border-right-width border-spacing border-style border-top border-top-color border-top-left-radius ' +
    'border-top-right-radius border-top-style border-top-width border-width bottom box-decoration-break box-shadow box-sizing caption-side clear clip-path color ' +
    'column-count column-fill column-gap column-rule column-rule-color column-rule-style column-rule-width columns column-span column-width container container-name container-type ' +
    'content counter-increment counter-reset cursor direction display empty-cells fill fill-opacity fill-rule flex flex-basis flex-direction flex-flow ' +
    'flex-grow flex-shrink flex-wrap float font font-family font-size font-style font-variant font-weight gap grid grid-area grid-auto-columns ' +
    'grid-auto-flow grid-auto-rows grid-column grid-column-end grid-column-start grid-row grid-row-end grid-row-start grid-template grid-template-areas ' +
    'backdrop-filter border-image border-image-outset border-image-repeat border-image-slice border-image-source border-image-width filter grid-template-columns grid-template-rows height inset isolation justify-content justify-items justify-self left letter-spacing line-height list-style list-style-image ' +
    'list-style-position list-style-type margin margin-bottom margin-left margin-right margin-top mask mask-clip mask-composite mask-image mask-mode ' +
    'mask-origin mask-position mask-repeat mask-size max-height max-width min-height min-width mix-blend-mode object-fit object-position opacity order outline outline-color outline-offset ' +
    'outline-style outline-width overflow overflow-wrap overflow-x overflow-y padding padding-bottom padding-left padding-right padding-top place-content place-items place-self pointer-events position quotes right rotate row-gap scale ' +
    'stop-color stop-opacity stroke stroke-dasharray stroke-dashoffset stroke-linecap stroke-linejoin stroke-miterlimit stroke-opacity stroke-width ' +
    'table-layout text-align text-decoration text-decoration-color text-decoration-line text-decoration-style text-decoration-thickness text-emphasis ' +
    'text-emphasis-color text-emphasis-position text-emphasis-style text-indent text-overflow text-shadow text-transform text-wrap text-wrap-mode text-wrap-style top transform transform-origin transition transition-delay transition-duration transition-property transition-timing-function translate vertical-align visibility white-space width word-break word-wrap ' +
    'z-index').split(' '));
  // More that style sheets may have here, or that do no harm: for `'filter' in element.style`, how pages ask what there is.
  const moreProperties = new Set(('all background-position-x background-position-y border-block border-inline border-inline-end border-inline-start font-display font-feature-settings ' +
    'font-stretch font-variant-ligatures font-variation-settings font-kerning font-optical-sizing inset-block inset-inline inset-inline-end inset-inline-start line-clamp margin-block margin-block-end margin-block-start margin-inline margin-inline-end margin-inline-start ' +
    'padding-block padding-block-end padding-block-start padding-inline padding-inline-end padding-inline-start scroll-behavior tab-size touch-action user-select will-change').split(' '));
  const knowsStyle = (k) => {
    if (typeof k !== 'string' || k.startsWith('--')) return false;
    const name = cssName(k), plain = name.replace(/^-webkit-/, '');
    return cssProperties.has(plain) || moreProperties.has(plain);
  };
  // A style attribute's declarations: name -> [value, whether it is important]. Those a style sheet would not take
  // are left out, as far as it is known here which these are.
  const takenStyles = new Map();
  const takesStyle = (name, v) => {
    if (name.startsWith('--')) return !v.includes(';') || splitOutside(v, ';').length === 1;
    if (!v || (v.includes(';') && splitOutside(v, ';').length > 1) || /!\s*important\s*$/i.test(v)) return false;
    if (!cssProperties.has(name)) return true;  // (not known here, but maybe elsewhere)
    if (/^\d+(\.\d+)?px$/.test(v) && /^(left|top|width|height)$/.test(name)) return true;
    const key = `${name}:${v}`;
    let ok = takenStyles.get(key);
    if (ok === undefined) {
      if (takenStyles.size > 2000) takenStyles.clear();
      takenStyles.set(key, ok = native.takesStyle(name, v) !== false);
    }
    return ok;
  };
  const splitOutside = (text, at) => {  // not within quotes, brackets or comments
    if (!/["'(\[{\\]|\/\*/.test(text)) return text.split(at);
    const out = [];
    let depth = 0, quote = '', from = 0;
    for (let i = 0; i < text.length; i++) {
      const c = text[i];
      if (c === '\\') i++;
      else if (quote) { if (c === quote) quote = ''; }
      else if (c === '"' || c === "'") quote = c;
      else if (c === '/' && text[i + 1] === '*') { const end = text.indexOf('*/', i + 2); text = text.slice(0, i) + (end < 0 ? '' : text.slice(end + 2)); i--; }
      else if (c === '(' || c === '[' || c === '{') depth++;
      else if (c === ')' || c === ']' || c === '}') depth = Math.max(0, depth - 1);
      else if (c === at && !depth) { out.push(text.slice(from, i)); from = i + 1; }
    }
    out.push(text.slice(from));
    return out;
  };
  // What a shorthand sets, for those that are told apart easily: its sides, or its two.
  const SIDES = ['top', 'right', 'bottom', 'left'];
  const shorthandParts = new Map([['margin', SIDES.map((s) => `margin-${s}`)], ['padding', SIDES.map((s) => `padding-${s}`)], ['inset', SIDES],
    ...['width', 'style', 'color'].map((k) => [`border-${k}`, SIDES.map((s) => `border-${s}-${k}`)]),
    ['overflow', ['overflow-x', 'overflow-y']], ['gap', ['row-gap', 'column-gap']]]);
  const shorthandOf = new Map();
  for (const [name, parts] of shorthandParts) for (const p of parts) shorthandOf.set(p, name);
  const partOf = (value, parts, i) => {
    if (/\bvar\(/.test(value)) return '';
    const v = splitOutside(value.trim().replace(/\s+/g, ' '), ' ');
    return parts.length === 2 ? v[i] ?? v[0] : v[i] ?? v[i - 2] ?? v[0];
  };
  const alphaText = (a) => { const two = +(a / 255).toFixed(2); return Math.round(two * 255) === a ? two : +(a / 255).toFixed(3); };
  // As browsers write it, where that is simple.
  const styleText = (name, v) => {
    if (name.startsWith('--')) return v;
    v = v.trim().replace(/(^|[\s(,-])\.(?=\d)/g, '$10.');
    if (/^[a-z-]+$/i.test(v) && !/^(animation|font-family|grid|counter|will-change|transition)/.test(name)) return v.toLowerCase();
    if (shorthandParts.has(name) && / /.test(v) && /^(margin|padding|inset|border-width|gap)$/.test(name)) {
      const parts = splitOutside(v.replace(/\s+/g, ' '), ' ');  // (calc(1px + 2px) is one, spaces and all)
      if (parts.length > 1) return parts.map((x) => styleText(name, x)).join(' ');
    }
    if (/^-?0+$/.test(v) && /^(width|height|(min|max)-(width|height)|top|left|right|bottom|(margin|padding)(-\w+)?|inset|border(-\w+)?-(width|radius)|gap|(row|column)-gap|font-size|letter-spacing|text-indent|flex-basis|outline-(width|offset))$/.test(name)) return '0px';
    if (/color$/.test(name)) {
      const hex = /^#([\da-f]{3,8})$/i.exec(v);
      if (hex && hex[1].length !== 5 && hex[1].length !== 7) {
        const d = hex[1].length < 6 ? hex[1].replace(/./g, '$&$&') : hex[1], n = [0, 2, 4].map((i) => parseInt(d.substr(i, 2), 16));
        return d.length === 6 || /ff$/i.test(d.slice(6)) ? `rgb(${n.join(', ')})` : `rgba(${n.join(', ')}, ${alphaText(parseInt(d.slice(6), 16))})`;
      }
      if (/^rgba?\([\d\s,.]+\)$/i.test(v) && v.includes(',')) return v.toLowerCase().replace(/\s*,\s*/g, ', ').replace(/\(\s+|\s+\)/g, (m) => m.trim());
    }
    return v;
  };
  const styleKept = new WeakMap();  // element -> [its attribute, what that says]
  const styleMap = (el) => {
    const text = toStr(el && el.getAttribute('style')), kept = styleKept.get(el);
    if (kept && kept[0] === text) return kept[1];
    const m = new Map();
    for (const part of splitOutside(text, ';')) {
      const i = part.indexOf(':');
      if (i <= 0) continue;
      const raw = part.slice(0, i).trim(), name = raw.startsWith('--') ? raw : raw.toLowerCase();
      let v = part.slice(i + 1).trim();
      const important = /\s*!\s*important$/i.exec(v);
      if (important) v = v.slice(0, important.index);
      if (takesStyle(name, v) && !(m.has(name) && m.get(name)[1] && !important)) stylePut(m, name, styleText(name, v), !!important);
    }
    if (el) styleKept.set(el, [text, m]);
    return m;
  };
  // Those of shorthands are kept one by one (but not what variables make of them).
  const stylePut = (m, name, v, important) => {
    const parts = shorthandParts.get(name), whole = shorthandOf.get(name);
    if (whole) m.delete(whole);
    else if (parts) {
      if (/\bvar\(/.test(v)) for (const p of parts) m.delete(p);
      else { m.delete(name); parts.forEach((p, i) => m.set(p, [partOf(v, parts, i), important])); return; }
    }
    m.set(name, [v, important]);
  };
  const together = (m, name) => {  // [value, important] of a shorthand whose parts are all there
    const parts = shorthandParts.get(name), all = parts.map((p) => m.get(p));
    if (all.some((x) => !x || x[1] !== all[0][1] || (/^(inherit|initial|unset|revert)$/.test(x[0]) && x[0] !== all[0][0]))) return null;
    const v = all.map((x) => x[0]);
    if (v.length === 4 && v[3] === v[1]) v.length = 3;
    if (v.length === 3 && v[2] === v[0]) v.length = 2;
    if (v.length === 2 && v[1] === v[0]) v.length = 1;
    return [v.join(' '), all[0][1]];
  };
  const styleWhole = (m) => {
    const out = [], done = new Set();
    for (const [k, own] of m) {
      if (done.has(k)) continue;
      const whole = shorthandOf.get(k), all = whole && together(m, whole);
      if (all) for (const p of shorthandParts.get(whole)) done.add(p);
      const [v, important] = all || own;
      out.push(`${all ? whole : k}: ${v}${important ? ' !important' : ''};`);
    }
    return out.join(' ');
  };
  const styleWrite = (el, m) => {
    const text = styleWhole(m);
    styleKept.set(el, [text, m]);
    el.setAttribute('style', text);
  };
  const styleRead = (el, name) => {
    const m = styleMap(el);
    return m.get(name) || (shorthandParts.has(name) && together(m, name)) || ['', false];
  };
  const styleDrop = (el, name) => {
    const m = styleMap(el), old = m.has(name) ? m.get(name)[0] : '';
    let any = m.delete(name);
    for (const p of shorthandParts.get(name) || []) any = m.delete(p) || any;
    if (any) styleWrite(el, m);
    return old;
  };
  const styleSet = (el, name, value, important = false) => {
    if (typeof value === 'symbol') throw new TypeError('Cannot convert a Symbol value to a string');
    let v = value === null ? '' : String(value);
    if (!name.startsWith('--')) v = v.trim();
    if (v === '') { styleDrop(el, name); return; }
    if (v.includes('(')) for (let open = v.split('(').length - v.split(')').length; open > 0 && !/["']/.test(v); open--) v += ')';
    if (!takesStyle(name, v)) return;
    const m = styleMap(el), had = m.get(name) || (shorthandParts.has(name) && together(m, name));
    v = styleText(name, v);
    if (had && had[0] === v && had[1] === important) return;
    stylePut(m, name, v, important);
    styleWrite(el, m);
  };
  const styleFunctions = {
    getPropertyValue: (el) => (p) => styleRead(el, cssProperty(p))[0],
    getPropertyPriority: (el) => (p) => (styleRead(el, cssProperty(p))[1] ? 'important' : ''),
    setProperty: (el) => (p, v, priority = '') => {
      priority = toStr(priority);
      if (priority && priority.toLowerCase() !== 'important') return;
      styleSet(el, cssProperty(p), v, !!priority);
    },
    removeProperty: (el) => (p) => styleDrop(el, cssProperty(p)),
    item: (el) => (i) => [...styleMap(el).keys()][i] || '',
  };
  const cssProperty = (p) => (/^--/.test(p = String(p)) ? p : p.toLowerCase());
  const styleProxy = (el) => new Proxy(new CSSStyleDeclaration(el), {
    get(t, k) {
      if (typeof k !== 'string') return t[k];
      if (k === 'cssText') return styleWhole(styleMap(el));
      if (k === 'length') return styleMap(el).size;
      if (Object.hasOwn(styleFunctions, k)) return styleFunctions[k](el);
      if (/^\d+$/.test(k)) return [...styleMap(el).keys()][k];
      if (k in t) return t[k];
      return styleRead(el, cssName(k))[0];
    },
    set(t, k, v) {
      if (typeof k !== 'string') t[k] = v;
      else if (k === 'cssText') el.setAttribute('style', toStr(v));
      else styleSet(el, cssName(k), v);
      return true;
    },
    has: (t, k) => k in t || (typeof k === 'string' && (k === 'cssText' || k === 'length' || Object.hasOwn(styleFunctions, k) || (/^\d+$/.test(k) ? +k < styleMap(el).size : knowsStyle(k)))),
  });
  G.CSSStyleDeclaration = CSSStyleDeclaration;
  define(E, 'style', function () { return styleProxy(this); }, function (v) { this.setAttribute('style', toStr(v)); });
  // Layout: nothing is laid out; elements report a plausible box so visibility checks pass.
  const rect = (el) => {
    const r = el instanceof Node ? native.layoutRect(el) : null;
    if (r) return new DOMRect(r[12], r[13], r[14], r[15]);
    const tag = el.localName;
    const big = tag === 'html' || tag === 'body' || tag === 'video' || tag === 'iframe';
    const w = big ? 1280 : 100, h = big ? 720 : 20;
    return new DOMRect(0, 0, w, h);
  };
  class DOMRectReadOnly {
    constructor(x = 0, y = 0, width = 0, height = 0) { value(this, '_r', [+x, +y, +width, +height]); }
    get x() { return this._r[0]; }
    get y() { return this._r[1]; }
    get width() { return this._r[2]; }
    get height() { return this._r[3]; }
    get top() { return Math.min(this.y, this.y + this.height); }
    get bottom() { return Math.max(this.y, this.y + this.height); }
    get left() { return Math.min(this.x, this.x + this.width); }
    get right() { return Math.max(this.x, this.x + this.width); }
    toJSON() { const { x, y, width, height, top, right, bottom, left } = this; return { x, y, width, height, top, right, bottom, left }; }
    static fromRect(o = {}) { return new this(o.x, o.y, o.width, o.height); }
  }
  class DOMRect extends DOMRectReadOnly {
    get x() { return this._r[0]; } set x(v) { this._r[0] = +v; }
    get y() { return this._r[1]; } set y(v) { this._r[1] = +v; }
    get width() { return this._r[2]; } set width(v) { this._r[2] = +v; }
    get height() { return this._r[3]; } set height(v) { this._r[3] = +v; }
  }
  value(G, 'DOMRectReadOnly', DOMRectReadOnly); value(G, 'DOMRect', DOMRect);
  value(E, 'getBoundingClientRect', function () { return rect(this); });
  value(E, 'getClientRects', function () { const r = rect(this), lines = r.width || r.height ? native.lineRects(this) : [], all = []; for (let i = 0; lines.length > 4 && i < lines.length; i += 4) all.push(new DOMRect(r.x + lines[i], r.y + lines[i + 1], lines[i + 2], lines[i + 3])); return listOf(all.length ? all : r.width || r.height ? [r] : []); });
  // What layoutRect gives: x, y, w, h (border box, in the viewport), the borders (left, top, right, bottom), the
  // size of what is inside, positioned, fixed, then the box as transforms turn and scale it. Null when nothing is laid out: rect()'s made-up box then.
  const rounded = (f, g) => function () { const b = native.layoutRect(this); return Math.round(b ? f.call(this, b) : g ? g(rect(this)) : 0); };
  const isRoot = (el) => el === el.ownerDocument.documentElement;
  define(E, 'offsetWidth', rounded((b) => b[2], (r) => r.width));
  define(E, 'offsetHeight', rounded((b) => b[3], (r) => r.height));
  define(E, 'clientWidth', rounded(function (b) { return isRoot(this) ? vw : Math.max(0, b[2] - b[4] - b[6]); }, (r) => r.width));
  define(E, 'clientHeight', rounded(function (b) { return isRoot(this) ? vh : Math.max(0, b[3] - b[5] - b[7]); }, (r) => r.height));
  define(E, 'clientLeft', rounded((b) => b[4]));
  define(E, 'clientTop', rounded((b) => b[5]));
  define(E, 'scrollWidth', rounded(function (b) { return isRoot(this) ? Math.max(vw, b[2], b[8]) : b[8]; }, (r) => r.width));
  define(E, 'scrollHeight', rounded(function (b) { return isRoot(this) ? Math.max(vh, b[3], b[9]) : b[9]; }, (r) => r.height));
  // Where an element is scrolled to: the root's is the page's; null when it does not scroll.
  const scrolledTo = (el) => (isRoot(el) ? native.scrollPosition() : native.elementScroll(el));
  const scrollElement = (el, x, y) => { if (isRoot(el)) native.scrollTo(x, y); else native.scrollElement(el, x, y); };
  for (const [p, i] of [['scrollLeft', 0], ['scrollTop', 1]]) {
    define(E, p, function () { return (scrolledTo(this) || [0, 0])[i]; }, function (v) {
      const at = scrolledTo(this);
      if (!at) return;
      at[i] = +v || 0;
      scrollElement(this, at[0], at[1]);
    });
  }
  const scrollBySteps = (add) => function (a, b) {
    const at = scrolledTo(this), [x, y] = a && typeof a === 'object' ? [a.left, a.top] : [a, b];
    if (at) scrollElement(this, x === undefined ? at[0] : (add ? at[0] : 0) + (+x || 0), y === undefined ? at[1] : (add ? at[1] : 0) + (+y || 0));
  };
  value(E, 'scrollTo', scrollBySteps(false)); value(E, 'scroll', scrollBySteps(false)); value(E, 'scrollBy', scrollBySteps(true));
  const offsetParent = (el) => {
    if (el === el.ownerDocument.body || isRoot(el)) return null;
    const own = native.layoutRect(el);
    if (!own) return el.parentElement;
    if (own[11] || (!own[2] && !own[3] && !own[8] && !own[9])) return null;
    for (let p = el.parentElement; p; p = p.parentElement) {
      if (p.localName === 'body') return p;
      const b = native.layoutRect(p);
      if (b[10] || (!own[10] && /^(td|th|table)$/.test(p.localName))) return p;
    }
    return null;
  };
  define(E, 'offsetParent', function () { return offsetParent(this); });
  for (const [p, i] of [['offsetLeft', 0], ['offsetTop', 1]]) {
    define(E, p, rounded(function (b) {
      const up = offsetParent(this);
      if (b[11]) return b[i];  // fixed: from the viewport
      const in_ = up && native.layoutRect(up);
      if (!in_ || (up.localName === 'body' && !in_[10])) return b[i] + native.scrollPosition()[i];  // from the document
      return b[i] - in_[i] - in_[4 + i] + native.scrolledWithin(this, up)[i];
    }));
  }
  value(E, 'scrollIntoView', function (how) {
    const o = how && typeof how === 'object' ? how : { block: how === false ? 'end' : 'start' };
    native.scrollIntoView(this, String(o.block || 'start'), String(o.inline || 'nearest'));
  });
  for (const m of ['releasePointerCapture', 'setPointerCapture']) value(E, m, function () {});
  value(E, 'focus', function () { if (focusable(this)) focusTo(this); });
  value(E, 'blur', function () { if (focusedEl === this) focusTo(null); });
  value(E, 'requestFullscreen', function () { return Promise.resolve(); });
  // What a click does when nothing prevented it.
  // Focus: what the remote moves between (links, buttons, form controls, tabindex), document.activeElement.
  const focusable = (el) => {
    if (!el || el.nodeType !== 1 || !el.isConnected) return false;
    const t = el.localName;
    if (/^(button|input|select|textarea)$/.test(t) && el.hasAttribute('disabled')) return false;
    if (el.hasAttribute('tabindex')) return true;
    if (t === 'a' || t === 'area') return el.hasAttribute('href');
    if (t === 'input') return (el.getAttribute('type') || '').toLowerCase() !== 'hidden';
    if (t === 'video' || t === 'audio') return el.hasAttribute('controls');
    const ce = el.getAttribute('contenteditable');
    return /^(button|select|textarea|summary|iframe)$/.test(t) || ce === '' || ce === 'true';
  };
  let focusedEl = null;
  function focusTo(el) {
    const old = focusedEl && focusedEl.isConnected ? focusedEl : null;
    if (el === old) return;
    focusedEl = el;
    native.setFocus(el);
    const FE = G.FocusEvent;
    if (old) {
      changed(old);
      dispatch(old, new FE('blur', { relatedTarget: el }));
      dispatch(old, new FE('focusout', { bubbles: true, composed: true, relatedTarget: el }));
    }
    if (el && focusedEl === el) {
      dispatch(el, new FE('focus', { relatedTarget: old }));
      dispatch(el, new FE('focusin', { bubbles: true, composed: true, relatedTarget: old }));
    }
  }
  // --- text typed into fields. What was typed or set is kept here, not in the attribute, with the caret; the
  // renderer is told of both. The engine writes it directly: a page's own `value` on the element (React has one,
  // to know what it set itself) sees only what scripts set, as in browsers.
  const typedText = /^(text|search|email|url|tel|password|number)$/;
  const inputTypes = new Set('hidden text search tel url email password date month week time datetime-local number range color checkbox radio file submit image reset button'.split(' '));
  const inputType = (el) => { const t = (el.getAttribute('type') || '').toLowerCase(); return inputTypes.has(t) ? t : 'text'; };
  const holdsText = (el) => el.localName === 'textarea' || (el.localName === 'input' && typedText.test(inputType(el)));
  const hasCaret = (el) => holdsText(el) && !(el.localName === 'input' && /^(email|number)$/.test(inputType(el)));  // for scripts
  const fields = new WeakMap();
  const field = (el) => { let f = fields.get(el); if (!f) fields.set(el, f = { text: undefined, from: 0, to: 0, dir: 'none', edited: false, placed: false }); return f; };
  const validNumber = /^-?(\d+(\.\d+)?|\.\d+)([eE][-+]?\d+)?$/;
  const sanitized = (el, v) => {
    if (el.localName === 'textarea') return v.replace(/\r\n?/g, '\n');
    if (el.localName !== 'input') return v;
    const t = inputType(el);
    if (t === 'number') return validNumber.test(v) ? v : '';
    if (typedText.test(t)) v = v.replace(/[\r\n]/g, '');
    return t === 'email' || t === 'url' ? v.trim() : v;
  };
  const defaultText = (el) => (el.localName === 'textarea' ? el.textContent : toStr(el.getAttribute('value')));
  // As it stands in the field, which for a number may not be one yet ("1.").
  const rawText = (el) => { const f = fields.get(el); return f && f.text !== undefined ? f.text : sanitized(el, defaultText(el)); };
  const valueOf = (el) => { const v = rawText(el); return el.localName === 'input' && inputType(el) === 'number' ? sanitized(el, v.replace(/\.$/, '')) : v; };
  const caretOf = (el) => { const f = field(el), n = rawText(el).length; return { from: Math.min(f.from, n), to: Math.min(f.to, n), dir: f.dir }; };
  const setCaret = (el, from, to = from, dir = 'none') => {
    const f = field(el), n = rawText(el).length;
    f.from = Math.min(from, n); f.to = Math.max(f.from, Math.min(to, n)); f.dir = dir;
    native.setCaret(el, f.from, f.to);
  };
  const setText = (el, v, caret) => { field(el).text = v; native.setValue(el, v); if (holdsText(el)) setCaret(el, caret); };
  const setValue = (el, v) => {
    v = sanitized(el, toStr(v));
    const same = v === rawText(el);
    if (same && field(el).text !== undefined) return;
    setText(el, v, same ? caretOf(el).to : v.length);
    field(el).typed = false;
  };
  // The focused control text is typed into, if it may be edited.
  const editable = () => {
    const el = focusedEl;
    return el && el.isConnected && holdsText(el) && !isDisabled(el) && !el.hasAttribute('readonly') ? el : null;
  };
  // Off, or in a <fieldset> that is (but for its legend).
  const isDisabled = (el) => {
    if (!/^(input|textarea|button|select|fieldset)$/.test(el.localName)) return false;
    if (el.hasAttribute('disabled')) return true;
    const set = el.parentElement && el.parentElement.closest('fieldset[disabled]');
    return !!set && !(set.querySelector('legend') || { contains: () => false }).contains(el);
  };
  // What the selection (or from..to) becomes; text typed goes in as far as the field takes it.
  function edit(el, type, data, from, to) {
    if (!dispatch(el, new G.InputEvent('beforeinput', { bubbles: true, cancelable: true, composed: true, inputType: type, data }))) return;
    if (!el.isConnected) return;
    const old = rawText(el), c = caretOf(el);
    if (from === undefined) { from = c.from; to = c.to; }
    let add = type === 'insertLineBreak' ? '\n' : data || '';
    if (el.localName === 'input') {
      add = add.replace(/[\r\n]/g, '');
      if (inputType(el) === 'number') add = add.replace(/[^\d.eE+-]/g, '');
    }
    const most = parseInt(el.getAttribute('maxlength'), 10);
    if (most >= 0) add = add.slice(0, Math.max(0, most - (old.length - (to - from))));
    if (!add && from === to) return;
    if (/[\ud800-\udbff]$/.test(add)) add = add.slice(0, -1);
    setText(el, old.slice(0, from) + add + old.slice(to), from + add.length);
    field(el).edited = field(el).typed = true;
    dispatch(el, new G.InputEvent('input', { bubbles: true, composed: true, inputType: type, data }));
  }
  const stepOver = (v, at, by) => {  // to the character before or after, whole
    at += by;
    while (at > 0 && at < v.length && (/[\udc00-\udfff\ufe0f\u200d]|[\u0300-\u036f]/.test(v[at]) || v[at - 1] === '\u200d')) at += by;
    return Math.max(0, Math.min(v.length, at));
  };
  const changed = (el) => { const f = fields.get(el); if (f && f.edited) { f.edited = false; dispatch(el, new Event('change', { bubbles: true })); } };
  const keyCodes = { Enter: 13, Backspace: 8, Delete: 46, Escape: 27, Tab: 9, ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Home: 36, End: 35, GoBack: 461, Unidentified: 229 };
  // On an American keyboard: [key, its code, with Shift]
  const signKeys = { ' ': ['Space', 32], '-': ['Minus', 189, '_'], '=': ['Equal', 187, '+'], '[': ['BracketLeft', 219, '{'], ']': ['BracketRight', 221, '}'], '\\': ['Backslash', 220, '|'],
    ';': ['Semicolon', 186, ':'], "'": ['Quote', 222, '"'], ',': ['Comma', 188, '<'], '.': ['Period', 190, '>'], '/': ['Slash', 191, '?'], '`': ['Backquote', 192, '~'] };
  const charKeys = new Map();
  for (const k in signKeys) { const [code, n, up] = signKeys[k]; charKeys.set(k, [code, n, false]); if (up) charKeys.set(up, [code, n, true]); }
  [...')!@#$%^&*('].forEach((c, i) => { charKeys.set(String(i), ['Digit' + i, 48 + i, false]); charKeys.set(c, ['Digit' + i, 48 + i, true]); });
  const keyEvent = (target, type, key, repeat = false) => {
    let code = key in keyCodes && key !== 'Unidentified' ? key : '', keyCode = keyCodes[key] || 0, shiftKey = false;
    if (/^[a-z]$/i.test(key)) { code = 'Key' + key.toUpperCase(); keyCode = key.toUpperCase().charCodeAt(0); shiftKey = key !== key.toLowerCase(); }
    else if (charKeys.has(key)) [code, keyCode, shiftKey] = charKeys.get(key);
    const char = type === 'keypress' ? (key === 'Enter' ? 13 : key.codePointAt(0)) : 0;
    return dispatch(target, new KeyboardEvent(type, { key, code, keyCode: char || keyCode, charCode: char, shiftKey, repeat, bubbles: true, cancelable: true, composed: true, view: G }));
  };
  // Enter in a field: the form's first submit button is clicked; without one, the form is sent when this is its
  // only field.
  function submitByEnter(el) {
    const form = el.form;
    if (!form) return;
    const all = [...form.elements], by = all.find(submits);
    if (by) { if (!isDisabled(by)) by.click(); }
    else if (all.filter((o) => o.localName === 'input' && !/^(hidden|checkbox|radio|file|submit|image|reset|button|range|color)$/.test(inputType(o))).length <= 1) form.requestSubmit();
  }
  const submits = (el) => (el.localName === 'button' ? el.type === 'submit' : el.localName === 'input' && /^(submit|image)$/.test(inputType(el)));

  // Boxes to tick: they change before the page hears of the click, and back if it does not want it.
  const firstChecked = new WeakMap();  // what the markup said
  const setChecked = (el, on) => {
    if (!firstChecked.has(el)) firstChecked.set(el, el.hasAttribute('checked'));
    if (on && inputType(el) === 'radio' && el.getAttribute('name')) {
      for (const o of (el.form || el.getRootNode()).querySelectorAll('input[type=radio]')) if (o !== el && o.name === el.name && o.form === el.form && o.hasAttribute('checked')) { if (!firstChecked.has(o)) firstChecked.set(o, true); o.removeAttribute('checked'); }
    }
    if (on !== el.hasAttribute('checked')) el.toggleAttribute('checked', on);
  };
  function clickOn(el, event, trusted) {
    const box = el.localName === 'input' && /^(checkbox|radio)$/.test(inputType(el)) ? el : null;
    if (!box) { if (dispatch(el, event, trusted)) activate(el); return; }
    const was = box.hasAttribute('checked'), radio = inputType(box) === 'radio';
    const other = radio && !was && box.getAttribute('name') ? [...(box.form || box.getRootNode()).querySelectorAll('input[type=radio][checked]')].find((o) => o.name === box.name && o.form === box.form) : null;
    setChecked(box, radio || !was);
    if (!dispatch(box, event, trusted)) { setChecked(box, was); if (other) setChecked(other, true); return; }
    if (box.hasAttribute('checked') === was || !box.isConnected) return;
    dispatch(box, new Event('input', { bubbles: true, composed: true }));
    dispatch(box, new Event('change', { bubbles: true }));
  }
  const activate = (target) => {
    for (let el = target; el && el.nodeType === 1; el = el.parentNode) {
      const tag = el.localName;
      if (submits(el)) {
        const form = el.form;
        if (form && !isDisabled(el) && !commanded(el)) form.requestSubmit(el);
        else if (!form) commanded(el);
        return;
      }
      if ((tag === 'button' || tag === 'input') && el.type === 'reset') { if (el.form && !isDisabled(el)) el.form.reset(); return; }
      if (tag === 'label') {
        const id = el.getAttribute('for');
        const control = id ? el.ownerDocument.getElementById(id) : el.querySelector('input,button,select,textarea');
        if (control && control !== target) control.click();
        return;
      }
      if (tag === 'button' || tag === 'input') { if (commanded(el)) return; }
      if (tag === 'summary' && el.parentNode && el.parentNode.localName === 'details') { el.parentNode.open = !el.parentNode.open; return; }
      // A media element with the browser's controls: a click (OK on the remote) plays or pauses it.
      if ((tag === 'video' || tag === 'audio') && el.hasAttribute('controls')) {
        if (el.paused || el.ended) el.play().catch(() => {});
        else el.pause();
        return;
      }
      if ((tag === 'a' || tag === 'area') && el.hasAttribute('href')) {
        const href = el.getAttribute('href');
        if (/^\s*javascript:/i.test(href)) {
          try { (0, eval)(decodeURIComponent(href.replace(/^\s*javascript:/i, ''))); } catch (e) { reportError(e); }
        } else {
          const url = typeof el.href === 'string' ? el.href : native.resolve(href) || href, where = targetOf(el.getAttribute('target'));
          if (where !== undefined) native.navigate(url, 'GET', '', '', where);
          else location.assign(url);  // a #fragment stays in this document
        }
        return;
      }
    }
  };
  value(E, 'click', function () {
    if (!isDisabled(this)) clickOn(this, new PointerEvent('click', { bubbles: true, cancelable: true, composed: true, view: G, pointerId: -1 }), false);
  });

  const H = HTMLElement.prototype;
  for (const p of ['title', 'lang', 'dir', 'accessKey']) reflect(H, p);
  reflect(H, 'hidden', 'hidden', 'bool');
  reflect(H, 'tabIndex', 'tabindex', 'int');
  define(H, 'isContentEditable', () => false);
  // Scripts ask whether these are there to know what the browser can do (React: 'oninput' in document).
  const handlerEvents = ('abort animationcancel animationend animationiteration animationstart auxclick beforeinput beforetoggle blur cancel canplay canplaythrough change click close contextmenu ' +
    'cuechange dblclick drag dragend dragenter dragleave dragover dragstart drop durationchange emptied ended error focus formdata gotpointercapture input invalid keydown keypress keyup load ' +
    'loadeddata loadedmetadata loadstart lostpointercapture mousedown mouseenter mouseleave mousemove mouseout mouseover mouseup pause play playing pointercancel pointerdown pointerenter ' +
    'pointerleave pointermove pointerout pointerover pointerup progress ratechange reset resize scroll scrollend securitypolicyviolation seeked seeking select selectionchange selectstart slotchange ' +
    'stalled submit suspend timeupdate toggle transitioncancel transitionend transitionrun transitionstart volumechange waiting wheel').split(' ');
  for (const ev of handlerEvents) {
    const name = 'on' + ev;
    for (const p of [H, Document.prototype]) {
      if (name in p) continue;
      const forWindow = p === H && /^(load|error|blur|focus|resize|scroll)$/.test(ev);  // the body's are the window's
      define(p, name, function () { return this === p ? null : forWindow && this.localName === 'body' ? G[name] : inlineHandler(this, name); }, function (v) {
        if (forWindow && this.localName === 'body') { G[name] = typeof v === 'function' ? v : null; return; }
        let set = handlers.get(this);
        if (!set) handlers.set(this, (set = Object.create(null)));
        set[name] = typeof v === 'function' ? v : this instanceof Element ? { not: this.getAttribute(name) } : null;
      });
    }
  }

  // HTML element interfaces, by tag.
  const byTag = new Map();
  const html = (name, tags, setup) => {
    const C = sub(name, HTMLElement);
    for (const t of tags) byTag.set(t, C.prototype);
    if (setup) setup(C.prototype);
    return C;
  };
  html('HTMLDetailsElement', ['details'], (p) => {
    reflect(p, 'name');
    define(p, 'open', function () { return this.hasAttribute('open'); }, function (v) {
      if (!!v === this.hasAttribute('open')) return;
      this.toggleAttribute('open', !!v);
      const group = v && this.getAttribute('name');
      if (group) for (const o of this.ownerDocument.querySelectorAll('details[open]')) if (o !== this && o.getAttribute('name') === group) o.open = false;
      native.post(() => dispatch(this, new ToggleEvent('toggle', { oldState: v ? 'closed' : 'open', newState: v ? 'open' : 'closed' })));
    });
  });
  // --- what is above the page: dialogs and popovers ---
  const layerOf = (el) => layers.find((l) => l.el === el);
  const addLayer = (el, modal, auto) => {
    layers.push({ el, modal, auto, from: focusedEl });
    native.setLayer(el, modal ? 1 : 2);
  };
  const dropLayer = (el) => {
    const l = layerOf(el);
    if (!l) return;
    layers.splice(layers.indexOf(l), 1);
    native.setLayer(el, 0);
    if (l.from && l.from.isConnected && (!focusedEl || el.contains(focusedEl))) focusTo(l.from);
  };
  const focusIn = (el) => {  // what asks for the focus, or the first that takes it
    const to = el.querySelector('[autofocus]') || (el.hasAttribute('autofocus') ? el : [...el.querySelectorAll('*')].find((e) => focusable(e) && e.getAttribute('tabindex') !== '-1'));
    focusTo(to || null);
  };
  const toggling = (el, name, open, cancelable = false) => new ToggleEvent(name, { cancelable, oldState: open ? 'closed' : 'open', newState: open ? 'open' : 'closed' });
  html('HTMLDialogElement', ['dialog'], (p) => {
    reflect(p, 'open', 'open', 'bool'); reflect(p, 'closedBy', 'closedby');
    define(p, 'returnValue', function () { return this._returned || ''; }, function (v) { this._returned = String(v); });
    const open = (el, modal) => {
      if (!dispatch(el, toggling(el, 'beforetoggle', true, true)) || el.hasAttribute('open')) return;
      el.setAttribute('open', '');
      if (modal) addLayer(el, true, false);
      focusIn(el);
      native.post(() => dispatch(el, toggling(el, 'toggle', true)));
    };
    value(p, 'show', function () {
      if (this.open && !layerOf(this)) return;
      if (this.open) throw new DOMException("Failed to execute 'show' on 'HTMLDialogElement': The dialog is already open as modal.", 'InvalidStateError');
      open(this, false);
    });
    value(p, 'showModal', function () {
      if (this.open && layerOf(this)) return;
      if (this.open) throw new DOMException("Failed to execute 'showModal' on 'HTMLDialogElement': The dialog is already open as non-modal, and therefore cannot be opened as modal.", 'InvalidStateError');
      if (!this.isConnected) throw new DOMException("Failed to execute 'showModal' on 'HTMLDialogElement': The element is not in a Document.", 'InvalidStateError');
      open(this, true);
    });
    value(p, 'close', function (result) {
      if (!this.open) return;
      dispatch(this, toggling(this, 'beforetoggle', false));
      this.removeAttribute('open');
      if (result !== undefined) this._returned = String(result);
      if (layerOf(this)) dropLayer(this);
      else if (focusedEl && this.contains(focusedEl)) focusTo(null);
      native.post(() => { dispatch(this, new Event('close')); dispatch(this, toggling(this, 'toggle', false)); });
    });
    value(p, 'requestClose', function (result) { if (this.open && dispatch(this, new Event('cancel', { cancelable: true }))) this.close(result); });
  });
  const popoverKind = (el) => { const v = el.getAttribute('popover'); return v === null ? null : /^(manual|hint)$/i.test(v) ? v.toLowerCase() : /^(|auto)$/i.test(v) ? 'auto' : 'manual'; };
  define(HTMLElement.prototype, 'popover', function () { return popoverKind(this); }, function (v) { if (v === null || v === undefined) this.removeAttribute('popover'); else this.setAttribute('popover', String(v)); });
  const refuse = (el, what) => {
    if (popoverKind(el) === null) throw new DOMException(`Failed to execute '${what}' on 'HTMLElement': Not supported on elements that do not have a valid value for the 'popover' attribute.`, 'NotSupportedError');
    if (!el.isConnected) throw new DOMException(`Failed to execute '${what}' on 'HTMLElement': Invalid on disconnected popover elements.`, 'InvalidStateError');
  };
  // Those that close by themselves, but for what `el` is in (or was opened from).
  const closePopovers = (el) => {
    for (const l of layers.slice().reverse()) if (l.auto && !(el && (l.el.contains(el) || l.by === el || (l.by && l.by.contains(el))))) l.el.hidePopover();
  };
  value(HTMLElement.prototype, 'showPopover', function (o = {}) {
    refuse(this, 'showPopover');
    if (layerOf(this)) return;
    if (!dispatch(this, toggling(this, 'beforetoggle', true, true)) || layerOf(this)) return;
    const auto = popoverKind(this) === 'auto';
    if (auto) closePopovers((o && o.source) || this);
    addLayer(this, false, auto);
    layerOf(this).by = (o && o.source) || null;
    if (this.querySelector('[autofocus]') || this.hasAttribute('autofocus')) focusIn(this);
    native.post(() => dispatch(this, toggling(this, 'toggle', true)));
  });
  value(HTMLElement.prototype, 'hidePopover', function () {
    refuse(this, 'hidePopover');
    if (!layerOf(this)) return;
    dispatch(this, toggling(this, 'beforetoggle', false));
    dropLayer(this);
    native.post(() => dispatch(this, toggling(this, 'toggle', false)));
  });
  value(HTMLElement.prototype, 'togglePopover', function (o) {
    const force = o && typeof o === 'object' ? o.force : o, is = !!layerOf(this);
    if (is && force !== true) this.hidePopover(); else if (!is && force !== false) this.showPopover(o && typeof o === 'object' ? o : {});
    return !!layerOf(this);
  });
  // A button that opens or closes something (popovertarget, command and commandfor); false for others.
  function commanded(button) {
    const doc = button.ownerDocument;
    const by = (name) => { const id = button.getAttribute(name); return id ? doc.getElementById(id) : null; };
    const command = (button.getAttribute('command') || '').toLowerCase(), at = command && by('commandfor');
    if (at) {
      if (!dispatch(at, Object.assign(new Event('command', { cancelable: true }), { command: button.getAttribute('command'), source: button }))) return true;
      if (command === 'show-modal' && at.showModal) { if (!at.open) at.showModal(); }
      else if (command === 'close' && at.close) at.close(button.hasAttribute('value') ? button.value : undefined);
      else if (command === 'request-close' && at.requestClose) at.requestClose(button.hasAttribute('value') ? button.value : undefined);
      else if (command === 'show-popover') at.showPopover({ source: button });
      else if (command === 'hide-popover') at.hidePopover();
      else if (command === 'toggle-popover') at.togglePopover({ source: button });
      return true;
    }
    const target = by('popovertarget');
    if (!target || popoverKind(target) === null) return false;
    const action = (button.getAttribute('popovertargetaction') || 'toggle').toLowerCase();
    if (action === 'show') target.showPopover({ source: button });
    else if (action === 'hide') target.hidePopover();
    else target.togglePopover({ source: button });
    return true;
  }
  html('HTMLDivElement', ['div']);
  html('HTMLSpanElement', ['span']);
  html('HTMLParagraphElement', ['p']);
  html('HTMLHeadElement', ['head']);
  html('HTMLBodyElement', ['body']);
  html('HTMLHtmlElement', ['html']);
  html('HTMLTitleElement', ['title'], (p) => define(p, 'text', function () { return this.textContent; }, function (v) { this.textContent = v; }));
  html('HTMLMetaElement', ['meta'], (p) => { reflect(p, 'name'); reflect(p, 'content'); reflect(p, 'httpEquiv', 'http-equiv'); reflect(p, 'charset'); });
  html('HTMLLinkElement', ['link'], (p) => { reflect(p, 'href', 'href', 'url'); reflect(p, 'rel'); reflect(p, 'type'); reflect(p, 'as'); reflect(p, 'crossOrigin', 'crossorigin'); reflect(p, 'integrity'); reflect(p, 'media'); });
  html('HTMLStyleElement', ['style'], (p) => { reflect(p, 'type'); reflect(p, 'media'); });
  html('HTMLScriptElement', ['script'], (p) => {
    reflect(p, 'src', 'src', 'url'); reflect(p, 'type'); reflect(p, 'charset'); reflect(p, 'crossOrigin', 'crossorigin');
    reflect(p, 'integrity'); reflect(p, 'referrerPolicy', 'referrerpolicy');
    define(p, 'async', function () { return this.hasAttribute('async') || native.scriptAsync(this); }, function (v) {
      native.scriptAsync(this, false);
      if (v) this.setAttribute('async', ''); else this.removeAttribute('async');
    });
    reflect(p, 'defer', 'defer', 'bool'); reflect(p, 'noModule', 'nomodule', 'bool');
    define(p, 'text', function () { return this.textContent; }, function (v) { this.textContent = toStr(v); });
  });
  G.HTMLScriptElement.supports = (t) => t === 'classic' || t === 'module';
  const anchorLike = (p) => {
    reflect(p, 'href', 'href', 'url'); reflect(p, 'target'); reflect(p, 'rel'); reflect(p, 'download');
    for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin', 'username', 'password']) {
      define(p, k, function () { try { return new URL(this.href)[k]; } catch (e) { return ''; } }, function (v) {
        try { const u = new URL(this.href); u[k] = v; this.href = u.href; } catch (e) { /* ignore */ }
      });
    }
    value(p, 'toString', function () { return this.href; });
  };
  value(G.HTMLScriptElement, 'supports', (type) => /^(classic|module|importmap)$/.test(type));
  html('HTMLAnchorElement', ['a'], anchorLike);
  html('HTMLAreaElement', ['area'], anchorLike);
  html('HTMLBaseElement', ['base'], (p) => reflect(p, 'href', 'href', 'url'));
  html('HTMLImageElement', ['img'], (p) => {
    reflect(p, 'src', 'src', 'url'); reflect(p, 'alt'); reflect(p, 'srcset'); reflect(p, 'sizes'); reflect(p, 'crossOrigin', 'crossorigin');
    reflect(p, 'loading'); reflect(p, 'decoding'); reflect(p, 'referrerPolicy', 'referrerpolicy');
    // The attribute, else the size it is drawn at, else its own.
    for (const [name, box, own] of [['width', 'offsetWidth', 'w'], ['height', 'offsetHeight', 'h']]) {
      define(p, name, function () {
        const n = parseInt(this.getAttribute(name), 10);
        return n >= 0 ? n : (native.drawn && this.isConnected && this[box]) || imageState(this)[own];
      }, function (v) { this.setAttribute(name, toStr(v)); });
    }
    // Load state (imageInfo, below): complete, the natural size, the URL loaded; decode() waits for it.
    define(p, 'complete', function () { return imageState(this).complete; });
    define(p, 'naturalWidth', function () { return imageState(this).w; });
    define(p, 'naturalHeight', function () { return imageState(this).h; });
    define(p, 'currentSrc', function () { return imageState(this).url; });
    value(p, 'decode', function () {
      const st = imageState(this);
      if (st.complete) return st.ok ? Promise.resolve() : Promise.reject(new DOMException('The image could not be decoded.', 'EncodingError'));
      return new Promise((resolve, reject) => st.waiters.push((ok) => (ok ? resolve() : reject(new DOMException('The image could not be decoded.', 'EncodingError')))));
    });
  });
  html('HTMLIFrameElement', ['iframe'], (p) => {
    reflect(p, 'src', 'src', 'url'); reflect(p, 'srcdoc'); reflect(p, 'name'); reflect(p, 'allow'); reflect(p, 'sandbox');
    reflect(p, 'referrerPolicy', 'referrerpolicy'); reflect(p, 'loading'); reflect(p, 'allowFullscreen', 'allowfullscreen', 'bool');
    reflect(p, 'width'); reflect(p, 'height'); reflect(p, 'frameBorder', 'frameborder'); reflect(p, 'scrolling');
    define(p, 'contentWindow', function () { return native.frameWindow(this); });
    define(p, 'contentDocument', function () { const w = native.frameWindow(this); try { return w ? w.document : null; } catch (e) { return null; } });
  });
  html('HTMLFrameElement', ['frame'], (p) => { reflect(p, 'src', 'src', 'url'); define(p, 'contentWindow', function () { return native.frameWindow(this); }); });
  html('HTMLObjectElement', ['object'], (p) => { reflect(p, 'data', 'data', 'url'); reflect(p, 'type'); });
  html('HTMLEmbedElement', ['embed'], (p) => { reflect(p, 'src', 'src', 'url'); reflect(p, 'type'); });
  // The name/value pairs a form submits (buttons, files and unchecked boxes left out).
  function formFields(form, by) {
    const out = [];
    for (const el of form.elements) {
      const name = el.getAttribute('name');
      if (!name || isDisabled(el) || !/^(input|select|textarea|button)$/.test(el.localName)) continue;
      const type = el.localName === 'input' ? inputType(el) : '';
      if (el === by && type !== 'image') { out.push([name, el.value]); continue; }  // the button that sent it
      if (el.localName === 'button' || /^(submit|image|reset|button|file)$/.test(type)) continue;
      if (el.localName === 'select') {
        for (const o of el.selectedOptions) if (!optionDisabled(o)) out.push([name, o.value]);
        continue;
      }
      if (/^(checkbox|radio)$/.test(type) && !el.hasAttribute('checked')) continue;
      out.push([name, el.value]);
    }
    return out;
  }
  // Where a link or a form's answer goes, for native.navigate: undefined is this window, which stands in for a new one too.
  const targetOf = (name) => {
    name = toStr(name).trim();
    if (!name || /^_(self|blank)$/i.test(name)) return undefined;
    if (/^_(top|parent)$/i.test(name)) return name.toLowerCase();
    return [...document.querySelectorAll('iframe,frame')].find((f) => f.getAttribute('name') === name) || name;
  };
  function sendForm(form, by) {
    const say = (name) => (by && by.getAttribute('form' + name)) || form.getAttribute(name) || '';
    const list = formFields(form, by), params = new URLSearchParams(list);
    const method = say('method').toLowerCase();
    const action = say('action') ? native.resolve(say('action')) || '' : native.url();
    if (/^javascript:/i.test(action)) { G.setTimeout(() => (0, eval)(decodeURIComponent(action.slice(11))), 0); return; }
    if (method === 'dialog') { form.closest('dialog')?.close(); return; }
    if (method !== 'post') { const u = new URL(action); u.search = params.toString(); native.navigate(u.href, 'GET', '', '', targetOf(say('target'))); return; }
    const enctype = say('enctype').toLowerCase();
    let body;
    if (enctype === 'multipart/form-data') { const fd = new FormData(); for (const [k, v] of list) fd.append(k, v); body = bodyOf(fd); }
    else if (enctype === 'text/plain') body = { data: list.map(([k, v]) => `${k}=${v}`).join('\r\n') + '\r\n', type: 'text/plain' };
    else body = { data: params.toString(), type: 'application/x-www-form-urlencoded' };
    native.navigate(action, 'POST', body.data, body.type, targetOf(say('target')));
  }
  const complain = (el) => { el.focus(); native.showMessage(el, el.validationMessage); };
  html('HTMLFormElement', ['form'], (p) => {
    reflect(p, 'action', 'action', 'url');
    for (const [k, all] of [['method', ['get', 'post', 'dialog']], ['enctype', ['application/x-www-form-urlencoded', 'multipart/form-data', 'text/plain']], ['encoding', null]]) {
      const name = all ? k : 'enctype', kinds = all || ['application/x-www-form-urlencoded', 'multipart/form-data', 'text/plain'];
      define(p, k, function () { const v = (this.getAttribute(name) || '').toLowerCase(); return kinds.includes(v) ? v : kinds[0]; }, function (v) { this.setAttribute(name, toStr(v)); });
    } reflect(p, 'name'); reflect(p, 'target');
    // the form's controls, also by name or id (form.elements.q, form.elements.namedItem('q'))
    define(p, 'elements', function () {
      const kinds = 'input,select,textarea,button,fieldset,output,object';
      return liveOf(() => {
        if (this.id && document.querySelector('[form]')) return Array.from(this.getRootNode().querySelectorAll(kinds)).filter((el) => el.form === this);  // also those elsewhere that name it
        return this._querySelectorAll(kinds);
      }, 'HTMLFormControlsCollection');
    });
    value(p, 'submit', function () { sendForm(this, null); });
    value(p, 'requestSubmit', function (by = null) {
      if (by && by.form !== this) throw new DOMException("Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not owned by this form element.", 'NotFoundError');
      if (!this.hasAttribute('novalidate') && !(by && by.hasAttribute('formnovalidate')) && !this.reportValidity()) return;
      if (!dispatch(this, new SubmitEvent('submit', { bubbles: true, cancelable: true, submitter: by }))) return;
      const method = (by && by.getAttribute('formmethod')) || this.getAttribute('method') || '';
      if (method.toLowerCase() === 'dialog') this.closest('dialog')?.close(by && by.hasAttribute('value') ? by.getAttribute('value') : undefined);
      else sendForm(this, by);
    });
    reflect(p, 'noValidate', 'novalidate', 'bool');
    define(p, 'length', function () { return this.elements.length; });
    value(p, 'checkValidity', function () { return [...this.elements].map((el) => !el.checkValidity || el.checkValidity()).every(Boolean); });
    // The first control that is wrong gets the focus, and what is wrong is said beside it.
    value(p, 'reportValidity', function () {
      const wrong = [...this.elements].filter((el) => el.willValidate && !el.validity.valid && dispatch(el, new Event('invalid', { cancelable: true })));
      if (wrong.length) complain(wrong[0]);
      return [...this.elements].every((el) => !el.willValidate || el.validity.valid);
    });
    value(p, 'reset', function () {
      if (!dispatch(this, new Event('reset', { bubbles: true, cancelable: true }))) return;
      for (const el of this.elements) {
        if (el.localName === 'select') { for (const o of optionsOf(el)) o._selected = undefined; el._none = undefined; for (const o of optionsOf(el)) native.setValue(o, o.hasAttribute('selected') ? '1' : '0'); native.setValue(el, ''); continue; }
        if (firstChecked.has(el)) setChecked(el, firstChecked.get(el));
        const f = fields.get(el);
        if (f && f.text !== undefined) { setText(el, sanitized(el, defaultText(el)), 0); f.text = undefined; f.edited = false; }
      }
    });
    // form.q: a control by name or id, as browsers' named properties (below the prototype's own:
    // form.action is still the action)
    Object.setPrototypeOf(p, new Proxy(Object.getPrototypeOf(p), {
      get(t, k, receiver) {
        if (typeof k === 'string' && !(k in t) && receiver !== p && receiver instanceof Node) {
          const el = receiver.elements.namedItem(k);
          if (el) return el;
        }
        return Reflect.get(t, k, receiver);
      },
    }));
  });
  const customMessages = new WeakMap();
  const flags = ['valueMissing', 'typeMismatch', 'patternMismatch', 'tooLong', 'tooShort', 'rangeUnderflow', 'rangeOverflow', 'stepMismatch', 'badInput', 'customError', 'valid'];
  class ValidityState {}
  for (const k of flags) define(ValidityState.prototype, k, function () { return faults(this._of)[k]; });
  function faults(el) {
    const out = {}, attr = (k) => el.getAttribute(k), v = el.value, t = el.localName === 'input' ? inputType(el) : el.localName;
    for (const k of flags) out[k] = false;
    out.customError = !!customMessages.get(el);
    if (el.hasAttribute('required')) {
      if (t === 'checkbox') out.valueMissing = !el.checked;
      else if (t === 'radio') out.valueMissing = !el.checked && ![...(el.form || el.getRootNode()).querySelectorAll('input[type=radio]')].some((o) => o.name === el.name && o.checked);
      else if (!/^(hidden|range|color|submit|image|reset|button)$/.test(t)) out.valueMissing = v === '';
    }
    if (v !== '' && holdsText(el)) {
      if (t === 'email') out.typeMismatch = !(el.hasAttribute('multiple') ? v.split(',').map((s) => s.trim()) : [v]).every((s) => /^[\w.!#$%&'*+/=?^`{|}~-]+@[a-z\d]([a-z\d-]{0,61}[a-z\d])?(\.[a-z\d]([a-z\d-]{0,61}[a-z\d])?)*$/i.test(s));
      if (t === 'url') { try { new URL(v); } catch (e) { out.typeMismatch = true; } }
      if (attr('pattern') !== null && t !== 'textarea' && t !== 'number') { try { out.patternMismatch = !new RegExp(`^(?:${attr('pattern')})$`, 'v').test(v); } catch (e) { /* not one: no check */ } }
      const f = fields.get(el), least = parseInt(attr('minlength'), 10);
      if (least > 0 && f && f.typed) out.tooShort = v.length < least;
      if (t === 'number') {
        const n = +v, step = attr('step');
        if (attr('min') && !isNaN(attr('min'))) out.rangeUnderflow = n < +attr('min');
        if (attr('max') && !isNaN(attr('max'))) out.rangeOverflow = n > +attr('max');
        if (!/^any$/i.test(step || '')) { const by = +step > 0 ? +step : 1, from = attr('min') && !isNaN(attr('min')) ? +attr('min') : +defaultText(el) || 0, k = (n - from) / by; out.stepMismatch = Math.abs(k - Math.round(k)) > 1e-7; }
      }
    }
    if (t === 'number') out.badInput = v === '' && rawText(el) !== '';
    out.valid = !flags.some((k) => k !== 'valid' && out[k]);
    return out;
  }
  const messageOf = (el) => {
    if (!el.willValidate) return '';
    const f = faults(el), t = el.localName === 'input' ? inputType(el) : el.localName, n = el.value.length;
    if (f.valid) return '';
    if (f.customError) return customMessages.get(el);
    if (f.badInput) return 'Please enter a number.';
    if (f.valueMissing) return t === 'checkbox' ? 'Please check this box if you want to proceed.' : t === 'radio' ? 'Please select one of these options.' : t === 'select' ? 'Please select an item in the list.' : 'Please fill out this field.';
    if (f.typeMismatch) return t === 'url' ? 'Please enter a URL.' : el.value.includes('@') ? 'Please enter an email address.' : `Please include an '@' in the email address. '${el.value}' is missing an '@'.`;
    if (f.patternMismatch) return 'Please match the requested format.' + (el.title ? ' ' + el.title : '');
    if (f.tooShort) return `Please lengthen this text to ${el.getAttribute('minlength')} characters or more (you are currently using ${n} character${n === 1 ? '' : 's'}).`;
    if (f.rangeUnderflow) return `Value must be greater than or equal to ${el.getAttribute('min')}.`;
    if (f.rangeOverflow) return `Value must be less than or equal to ${el.getAttribute('max')}.`;
    return 'Please enter a valid value.';
  };
  const formOf = (el) => {
    const id = el.getAttribute('form');
    if (id === null) return el.closest('form');
    const f = id && el.getRootNode().querySelector('#' + CSS.escape(id));
    return f && f.localName === 'form' ? f : null;
  };
  const formControl = (p) => {
    reflect(p, 'name'); reflect(p, 'disabled', 'disabled', 'bool'); reflect(p, 'autocomplete'); reflect(p, 'required', 'required', 'bool');
    define(p, 'form', function () { return formOf(this); });
    define(p, 'labels', function () {
      const all = this.id ? [...this.getRootNode().querySelectorAll('label')].filter((l) => l.getAttribute('for') === this.id) : [], up = this.closest('label');
      return listOf(up && !up.hasAttribute('for') && !all.includes(up) ? [up, ...all] : all);
    });
    define(p, 'willValidate', function () { return !isDisabled(this) && !this.hasAttribute('readonly') && !/^(hidden|reset|button)$/.test(this.type); });
    define(p, 'validity', function () { const v = new ValidityState(); value(v, '_of', this); return v; });
    define(p, 'validationMessage', function () { return messageOf(this); });
    value(p, 'setCustomValidity', function (m) { customMessages.set(this, toStr(m)); });
    value(p, 'checkValidity', function () { if (!this.willValidate || faults(this).valid) return true; dispatch(this, new Event('invalid', { cancelable: true })); return false; });
    value(p, 'reportValidity', function () { if (!this.willValidate || faults(this).valid) return true; if (dispatch(this, new Event('invalid', { cancelable: true }))) complain(this); return false; });
  };
  const textControl = (p) => {
    formControl(p);
    reflect(p, 'placeholder'); reflect(p, 'readOnly', 'readonly', 'bool');
    for (const [k, name] of [['maxLength', 'maxlength'], ['minLength', 'minlength']]) define(p, k, function () { const n = parseInt(this.getAttribute(name), 10); return n >= 0 ? n : -1; }, function (v) { this.setAttribute(name, String(v | 0)); });
    // The caret, in UTF-16 units; kinds that have none for scripts say null, and throw when it is set.
    const need = (el, what) => { if (!hasCaret(el)) throw new DOMException(`Failed to ${what} on 'HTMLInputElement': The input element's type ('${el.type}') does not support selection.`, 'InvalidStateError'); };
    const place = (el, from, to, dir) => { const was = caretOf(el); setCaret(el, Math.min(from, to), to, /^(forward|backward)$/.test(dir) ? dir : 'none'); field(el).placed = true; const now = caretOf(el); if (was.from !== now.from || was.to !== now.to) G.setTimeout(() => dispatch(el, new Event('select', { bubbles: true })), 0); };
    define(p, 'selectionStart', function () { return hasCaret(this) ? caretOf(this).from : null; }, function (v) { need(this, "set the 'selectionStart' property"); const c = caretOf(this); place(this, v >>> 0, Math.max(v >>> 0, c.to), c.dir); });
    define(p, 'selectionEnd', function () { return hasCaret(this) ? caretOf(this).to : null; }, function (v) { need(this, "set the 'selectionEnd' property"); const c = caretOf(this); place(this, c.from, v >>> 0, c.dir); });
    define(p, 'selectionDirection', function () { return hasCaret(this) ? (caretOf(this).dir === 'none' ? 'forward' : caretOf(this).dir) : null; }, function (v) { need(this, "set the 'selectionDirection' property"); const c = caretOf(this); place(this, c.from, c.to, v); });
    value(p, 'setSelectionRange', function (from, to, dir) { need(this, "execute 'setSelectionRange'"); place(this, from >>> 0, to >>> 0, dir); });
    value(p, 'select', function () { if (holdsText(this)) place(this, 0, rawText(this).length); });
    value(p, 'setRangeText', function (text, from, to, mode = 'preserve') {
      need(this, "execute 'setRangeText'");
      const v = rawText(this), c = caretOf(this);
      if (from === undefined) { from = c.from; to = c.to; }
      from = Math.min(from >>> 0, v.length); to = Math.min(to >>> 0, v.length);
      if (from > to) throw new DOMException("Failed to execute 'setRangeText': The provided start value is larger than the provided end value.", 'IndexSizeError');
      text = String(text);
      setText(this, v.slice(0, from) + text + v.slice(to), 0);
      const end = from + text.length, moved = (at, last) => (at > to ? at + text.length - (to - from) : at > from ? (last ? end : from) : at);
      if (mode === 'select') setCaret(this, from, end);
      else if (mode === 'start') setCaret(this, from);
      else if (mode === 'end') setCaret(this, end);
      else setCaret(this, moved(c.from, false), moved(c.to, true));
    });
  };
  html('HTMLInputElement', ['input'], (p) => {
    textControl(p); reflect(p, 'min'); reflect(p, 'max'); reflect(p, 'step');
    define(p, 'type', function () { return inputType(this); }, function (v) { this.setAttribute('type', toStr(v)); });
    // Some kinds have their value in the attribute only.
    define(p, 'value', function () {
      const t = inputType(this);
      if (/^(checkbox|radio)$/.test(t)) return this.getAttribute('value') ?? 'on';
      return t === 'file' ? '' : /^(hidden|submit|image|reset|button)$/.test(t) ? toStr(this.getAttribute('value')) : valueOf(this);
    }, function (v) {
      const t = inputType(this);
      if (/^(checkbox|radio|hidden|submit|image|reset|button)$/.test(t)) this.setAttribute('value', toStr(v));
      else if (t !== 'file') setValue(this, v);
    });
    define(p, 'defaultValue', function () { return toStr(this.getAttribute('value')); }, function (v) { this.setAttribute('value', toStr(v)); });
    define(p, 'valueAsNumber', function () { return /^(number|range)$/.test(inputType(this)) && this.value !== '' ? +this.value : NaN; }, function (v) { this.value = isNaN(v) ? '' : String(v); });
    for (const [k, by] of [['stepUp', 1], ['stepDown', -1]]) value(p, k, function (n = 1) { const s = +this.getAttribute('step') > 0 ? +this.getAttribute('step') : 1; this.value = String(+((+this.value || 0) + by * n * s).toFixed(10)); });
    define(p, 'checked', function () { return this.hasAttribute('checked'); }, function (v) { setChecked(this, !!v); });
    define(p, 'defaultChecked', function () { return firstChecked.has(this) ? firstChecked.get(this) : this.hasAttribute('checked'); }, function (v) {
      if (firstChecked.has(this)) firstChecked.set(this, !!v); else this.toggleAttribute('checked', !!v);
    });
    define(p, 'indeterminate', function () { return !!field(this).between; }, function (v) { field(this).between = !!v; });
    define(p, 'list', function () { const id = this.getAttribute('list'), l = id && document.getElementById(id); return l && l.localName === 'datalist' ? l : null; });
    reflect(p, 'pattern'); reflect(p, 'accept'); reflect(p, 'multiple', 'multiple', 'bool'); define(p, 'files', () => []);
    for (const k of ['Action', 'Enctype', 'Method', 'Target']) reflect(p, 'form' + k, 'form' + k.toLowerCase());
  });
  html('HTMLTextAreaElement', ['textarea'], (p) => {
    textControl(p);
    define(p, 'type', () => 'textarea');
    define(p, 'value', function () { return valueOf(this); }, function (v) { setValue(this, v); });
    define(p, 'defaultValue', function () { return this.textContent; }, function (v) { this.textContent = toStr(v); });
    define(p, 'textLength', function () { return valueOf(this).length; });
    for (const [k, n] of [['rows', 2], ['cols', 20]]) define(p, k, function () { const v = parseInt(this.getAttribute(k), 10); return v > 0 ? v : n; }, function (v) { this.setAttribute(k, String(v >>> 0)); });
  });
  html('HTMLButtonElement', ['button'], (p) => {
    formControl(p);
    define(p, 'type', function () { const t = (this.getAttribute('type') || '').toLowerCase(); return /^(button|reset)$/.test(t) ? t : 'submit'; }, function (v) { this.setAttribute('type', toStr(v)); });
    define(p, 'value', function () { return toStr(this.getAttribute('value')); }, function (v) { this.setAttribute('value', toStr(v)); });
    for (const k of ['Action', 'Enctype', 'Method', 'Target']) reflect(p, 'form' + k, 'form' + k.toLowerCase());
  });
  // <select>. Which options are chosen starts as their `selected` attributes say and is then kept on each
  // option (_selected), as browsers do; the renderer hears of it as the option's value ("1", "0").
  const marked = (o) => (o._selected === undefined ? o.hasAttribute('selected') : o._selected);
  const optionsOf = (sel) => Array.from(sel.querySelectorAll('option'));
  const dropDown = (sel) => !sel.multiple && !(sel.size > 1);
  const optionDisabled = (o) => o.hasAttribute('disabled') || !!(o.parentNode && o.parentNode.localName === 'optgroup' && o.parentNode.hasAttribute('disabled'));
  const chosen = (sel) => {
    const all = optionsOf(sel);
    const on = all.filter(marked);
    if (sel.multiple) return on;
    if (on.length) return [on[on.length - 1]];  // of several, the last
    if (!dropDown(sel) || sel._none === all.length) return [];  // _none: a script chose nothing from these
    const first = all.find((o) => !optionDisabled(o));
    return first ? [first] : [];
  };
  function choose(sel, options) {
    const all = optionsOf(sel);
    sel._none = options.length ? undefined : all.length;
    for (const o of all) {
      const on = options.includes(o);
      if (o._selected === on) continue;
      o._selected = on;
      native.setValue(o, on ? '1' : '0');
    }
    native.setValue(sel, '');  // the closed control shows the choice: drawn again
  }
  // The open list is the renderer's; it answers through the hook choose().
  let openedSelect = null;
  function openSelect(sel) {
    if (sel.hasAttribute('disabled')) return;
    const all = optionsOf(sel), on = chosen(sel), rows = [];
    const add = (o, grouped) => rows.push([o.label, all.indexOf(o), optionDisabled(o), on.includes(o), grouped]);
    for (const c of sel.children) {
      if (c.localName === 'option') add(c, false);
      else if (c.localName === 'optgroup') {
        rows.push([c.label, -1, true, false, false]);
        for (const o of c.children) if (o.localName === 'option') add(o, true);
      }
    }
    if (on.length || all.length) openedSelect = native.openSelect(sel, sel.multiple, rows) ? sel : null;
  }
  function chooseFromList(index) {
    const sel = openedSelect;
    if (index < 0 || !sel) { openedSelect = null; return; }
    const o = optionsOf(sel)[index];
    if (!sel.multiple) openedSelect = null;
    if (!o || (!sel.multiple && chosen(sel)[0] === o)) return;
    choose(sel, sel.multiple ? optionsOf(sel).filter((x) => (x === o ? !marked(x) : marked(x))) : [o]);
    dispatch(sel, new Event('input', { bubbles: true, composed: true }));
    dispatch(sel, new Event('change', { bubbles: true }));
  }
  const ofSelect = (o) => o.closest('select');
  // select.options: the options now in it, which can be set by index and cut short by length.
  const optionList = (sel) => new Proxy(Object.create(listProtos.HTMLCollection), {
    get(t, k, r) {
      const all = optionsOf(sel);
      if (typeof k === 'string' && /^\d+$/.test(k)) return all[k];
      switch (k) {
        case 'length': return all.length;
        case 'selectedIndex': return sel.selectedIndex;
        case 'add': return (o, before) => sel.add(o, before);
        case 'remove': return (i) => sel.remove(i);
        case 'item': return (i) => all[i] || null;
        case 'namedItem': return (n) => all.find((o) => o.id === n || o.getAttribute('name') === n) || null;
        case Symbol.toStringTag: return 'HTMLOptionsCollection';
        default: { const v = all[k]; return typeof v === 'function' ? v.bind(all) : v; }
      }
    },
    set(t, k, v) {
      if (k === 'length') { for (const o of optionsOf(sel).slice(Math.max(0, v | 0))) o.remove(); return true; }
      if (k === 'selectedIndex') { sel.selectedIndex = v; return true; }
      if (!/^\d+$/.test(String(k))) return true;
      const old = optionsOf(sel)[k];
      if (v === null) { if (old) old.remove(); } else if (old) old.replaceWith(v); else sel.appendChild(v);
      return true;
    },
    has: (t, k) => k in optionsOf(sel),
    ownKeys: () => optionsOf(sel).map((o, i) => String(i)),
    getOwnPropertyDescriptor(t, k) {
      const o = optionsOf(sel)[k];
      return o && { value: o, configurable: true, enumerable: true, writable: true };
    },
  });
  html('HTMLSelectElement', ['select'], (p) => {
    formControl(p);
    reflect(p, 'multiple', 'multiple', 'bool'); reflect(p, 'size', 'size', 'int');
    define(p, 'type', function () { return this.multiple ? 'select-multiple' : 'select-one'; });
    define(p, 'options', function () { return this._options || (this._options = optionList(this)); },
      () => {});
    define(p, 'length', function () { return optionsOf(this).length; }, function (v) { this.options.length = v; });
    define(p, 'selectedOptions', function () { return chosen(this); });
    define(p, 'selectedIndex', function () { const c = chosen(this); return c.length ? optionsOf(this).indexOf(c[0]) : -1; },
      function (v) { const o = optionsOf(this)[v | 0]; choose(this, o ? [o] : []); });
    define(p, 'value', function () { const c = chosen(this); return c.length ? c[0].value : ''; },
      function (v) { const o = optionsOf(this).find((x) => x.value === toStr(v)); choose(this, o ? [o] : []); });
    value(p, 'add', function (o, before) {
      const at = typeof before === 'number' ? optionsOf(this)[before] : before;
      if (at) at.parentNode.insertBefore(o, at); else this.appendChild(o);
    });
    value(p, 'remove', function (i) {
      if (arguments.length === 0) { E.remove.call(this); return; }
      const o = optionsOf(this)[i];
      if (o) o.remove();
    });
    value(p, 'showPicker', function () { openSelect(this); });
    value(p, 'item', function (i) { return optionsOf(this)[i] || null; });
    value(p, 'namedItem', function (n) { return this.options.namedItem(n); });
    value(p, Symbol.iterator, function () { return optionsOf(this)[Symbol.iterator](); });
  });
  html('HTMLOptGroupElement', ['optgroup'], (p) => { reflect(p, 'label'); reflect(p, 'disabled', 'disabled', 'bool'); });
  html('HTMLOptionElement', ['option'], (p) => {
    reflect(p, 'defaultSelected', 'selected', 'bool'); reflect(p, 'disabled', 'disabled', 'bool');
    define(p, 'selected', function () { const s = ofSelect(this); return s ? chosen(s).includes(this) : marked(this); }, function (v) {
      const s = ofSelect(this);
      if (!s) { this._selected = !!v; native.setValue(this, v ? '1' : '0'); return; }
      if (s.multiple) choose(s, optionsOf(s).filter((o) => (o === this ? v : marked(o))));
      else if (v) choose(s, [this]);
      else if (chosen(s)[0] === this) { const first = optionsOf(s).find((o) => !optionDisabled(o)); choose(s, dropDown(s) && first ? [first] : []); }
    });
    define(p, 'index', function () { const s = ofSelect(this); return s ? optionsOf(s).indexOf(this) : 0; });
    define(p, 'form', function () { const s = ofSelect(this); return s ? s.form : null; });
    define(p, 'text', function () { return this.textContent.replace(/[ \t\n\f\r]+/g, ' ').trim(); }, function (v) { this.textContent = toStr(v); });
    define(p, 'label', function () { const v = this.getAttribute('label'); return v || this.text; }, function (v) { this.setAttribute('label', toStr(v)); });
    define(p, 'value', function () { const v = this.getAttribute('value'); return v === null ? this.text : v; }, function (v) { this.setAttribute('value', toStr(v)); });
  });
  html('HTMLLabelElement', ['label'], (p) => reflect(p, 'htmlFor', 'for'));
  html('HTMLUListElement', ['ul']); html('HTMLOListElement', ['ol']); html('HTMLLIElement', ['li']);
  html('HTMLTableElement', ['table']); html('HTMLTableRowElement', ['tr']); html('HTMLTableCellElement', ['td', 'th']);
  html('HTMLTableSectionElement', ['thead', 'tbody', 'tfoot']); html('HTMLTableCaptionElement', ['caption']); html('HTMLTableColElement', ['col', 'colgroup'], (p) => define(p, 'span', function () { const v = parseInt(this.getAttribute('span'), 10); return v > 0 ? v : 1; }, function (v) { this.setAttribute('span', toStr(v)); }));
  html('HTMLHeadingElement', ['h1', 'h2', 'h3', 'h4', 'h5', 'h6']);
  html('HTMLBRElement', ['br']); html('HTMLHRElement', ['hr']); html('HTMLPreElement', ['pre']);
  html('HTMLTemplateElement', ['template']);
  html('HTMLSourceElement', ['source'], (p) => { reflect(p, 'src', 'src', 'url'); reflect(p, 'type'); reflect(p, 'srcset'); reflect(p, 'media'); });
  html('HTMLTrackElement', ['track'], (p) => {
    reflect(p, 'src', 'src', 'url'); reflect(p, 'kind'); reflect(p, 'label'); reflect(p, 'srclang');
    define(p, 'default', function () { return this.hasAttribute('default'); }, function (v) { if (v) this.setAttribute('default', ''); else this.removeAttribute('default'); });
    define(p, 'track', function () {
      const t = trackFor(this);
      const m = this.parentNode;
      if (m && /^(VIDEO|AUDIO)$/.test(m.tagName)) { const l = m.textTracks; if (!l._tracks.includes(t)) l._add(t); }
      return t;
    });
    define(p, 'readyState', function () { return trackFor(this)._ready; });
    for (const [k, v] of [['NONE', 0], ['LOADING', 1], ['LOADED', 2], ['ERROR', 3]]) value(p, k, v);
  });
  // Media: nothing plays, but players see a capable element; the URLs they give it are what we sniff.
  const media = (p) => {
    reflect(p, 'preload'); reflect(p, 'crossOrigin', 'crossorigin');
    for (const b of ['autoplay', 'loop', 'controls', 'playsInline', 'defaultMuted']) reflect(p, b, b.toLowerCase(), 'bool');
    const host = native.mediaHost;
    // Without a host nothing plays, but players see a capable element; the URLs they give it are what we sniff.
    const state = (el) => el._media || (el._media = { paused: true, time: 0, volume: 1, muted: false, rate: 1, duration: NaN, ready: 0,
      ended: false, seeking: false, waiting: false, error: null, w: 0, h: 0, phase: 'idle', lastUpdate: 0 });
    const later = (el, type) => native.post(() => dispatch(el, new Event(type)));
    // A MediaSource by its object URL, from src or (on load()) a <source> child, as Shaka attaches one.
    const detachSource = (el) => {
      if (el._mse && el._mse._media === el) {
        const old = el._mse; el._mse = null; old._media = null; old.readyState = 'closed';
        native.post(() => dispatch(old, new Event('sourceclose')));
      }
    };
    const attachSource = (el, url) => {
      const ms = blobs.get(url);
      if (typeof MediaSource === 'function' && ms instanceof MediaSource) { ms._attach(el); return true; }
      return false;
    };
    define(p, 'src', function () { const v = this.getAttribute('src'); return v === null ? '' : (native.resolve(v) || v); }, function (v) {
      const st = state(this);
      if (host) { st.paused = true; st.ended = false; st.ready = 0; st.time = 0; st.duration = NaN; st.error = null; }
      detachSource(this);
      this.setAttribute('src', toStr(v));
      attachSource(this, toStr(v));
    });
    define(p, 'srcObject', function () { return this._srcObject || null; }, function (v) {
      this._srcObject = v;
      if (typeof MediaSource === 'function' && v instanceof MediaSource) v._attach(this);
    });
    define(p, 'currentSrc', function () { const s = this.src; if (s) return s; const so = this.querySelector('source'); return so ? so.src : ''; });
    define(p, 'paused', function () { return state(this).paused; });
    define(p, 'ended', function () { return state(this).ended; });
    define(p, 'seeking', function () { return state(this).seeking; });
    // Encrypted Media Extensions: no key systems, so no MediaKeys to set (null clears none)
    define(p, 'mediaKeys', function () { return null; });
    value(p, 'setMediaKeys', function (keys) {
      return keys == null ? Promise.resolve() : Promise.reject(new DOMException('No key systems', 'NotSupportedError'));
    });
    define(p, 'readyState', function () { return host ? state(this).ready : 4; });
    define(p, 'networkState', function () { return host ? (state(this).phase === 'idle' ? 0 : 2) : 1; });
    define(p, 'duration', function () {
      const d = state(this).duration;
      return this._mse && this._mse._media === this && !(d > 0) ? this._mse.duration : d;
    });
    define(p, 'error', function () { return state(this).error; });
    define(p, 'currentTime', function () { return state(this).time; }, function (v) {
      const st = state(this);
      st.time = +v || 0;
      if (host && native.mediaCommand(this, 'seek', st.time)) { st.seeking = true; later(this, 'seeking'); }
    });
    const volume = (el) => { const st = state(el); native.mediaCommand(el, 'volume', st.volume, st.muted); later(el, 'volumechange'); };
    define(p, 'volume', function () { return state(this).volume; }, function (v) { state(this).volume = Math.max(0, Math.min(1, +v)); volume(this); });
    define(p, 'muted', function () { return state(this).muted; }, function (v) { state(this).muted = !!v; volume(this); });
    define(p, 'playbackRate', function () { return state(this).rate; }, function (v) {
      const st = state(this);
      if (+v === st.rate) return;
      st.rate = +v;
      if (host && st.rate > 0) native.mediaCommand(this, 'rate', st.rate);
      later(this, 'ratechange');
    });
    define(p, 'defaultPlaybackRate', () => 1, () => {});
    const ranges = (end) => timeRangesOf(end > 0 ? [[0, end]] : []);
    // A MediaSource: what all its buffers hold (the intersection of their ranges).
    const mseBuffered = (ms) => {
      let out = null;
      for (const b of ms.sourceBuffers) {
        const r = b.buffered, list = [];
        for (let i = 0; i < r.length; i++) list.push([r.start(i), r.end(i)]);
        if (out === null) { out = list; continue; }
        const both = [];
        for (const [s1, e1] of out) for (const [s2, e2] of list) { const s = Math.max(s1, s2), e = Math.min(e1, e2); if (e > s) both.push([s, e]); }
        out = both;
      }
      return timeRangesOf(out || []);
    };
    define(p, 'buffered', function () {
      if (this._mse && this._mse._media === this) return mseBuffered(this._mse);
      return ranges(host ? state(this).time : 0);
    });
    define(p, 'played', function () { return ranges(host ? state(this).time : 0); });
    define(p, 'seekable', function () { const d = state(this).duration; return ranges(isFinite(d) ? d : 0); });
    // Chrome has no audioTracks or videoTracks (behind a flag), and players test for them.
    const tracksOf = (el) => {
      const st = state(el);
      if (!st.textTracks) {
        st.textTracks = makeTextTrackList();
        for (const t of el.querySelectorAll('track')) st.textTracks._add(trackFor(t));
      }
      return st.textTracks;
    };
    define(p, 'textTracks', function () { return tracksOf(this); });
    value(p, 'canPlayType', (t) => (/mpegurl|dash\+xml|mp4|webm|mp2t|aac|mpeg|ogg|matroska/i.test(t) ? 'maybe' : ''));
    value(p, 'load', function () {
      const s = this.currentSrc;
      if (this._mse && this._mse._media === this && blobs.get(s) === this._mse) return;  // already its source
      detachSource(this);
      if (s && attachSource(this, s)) return;
      if (host) {
        // All of the source before is forgotten: an element without one is as new.
        const st = state(this);
        if (st.phase !== 'idle') { later(this, 'abort'); later(this, 'emptied'); }
        Object.assign(st, { paused: true, ended: false, seeking: false, waiting: false, error: null, ready: 0, time: 0, duration: NaN, w: 0, h: 0, phase: 'idle' });
        native.mediaCommand(this, 'load');
      }
      else if (s) native.media(s, 'media');
    });
    value(p, 'play', function () {
      const st = state(this);
      if (host) native.mediaCommand(this, 'play');
      else { const s = this.currentSrc; if (s) native.media(s, 'media'); }
      if (st.ended) { st.ended = false; if (host) native.mediaCommand(this, 'seek', 0); }
      if (st.paused) {
        st.paused = false;
        later(this, 'play');
        if (!host) later(this, 'playing');
      }
      return Promise.resolve();
    });
    value(p, 'pause', function () {
      const st = state(this);
      if (host) native.mediaCommand(this, 'pause');
      if (!st.paused) { st.paused = true; later(this, 'pause'); }
    });
    value(p, 'addTextTrack', function (kind, label, language) {
      if (!/^(subtitles|captions|descriptions|chapters|metadata)$/.test(kind)) throw new TypeError("The provided value '" + kind + "' is not a valid TextTrackKind.");
      const t = makeTextTrack(kind, label, language, '', 'hidden');
      tracksOf(this)._add(t);
      return t;
    });
    value(p, 'fastSeek', function (t) { this.currentTime = t; });
    // What the host reports (Browser::media_state), as the events a page listens for.
    mediaReport = (el, s) => {
      const st = state(el);
      const fire = (t) => dispatch(el, new Event(t));
      const prev = st.phase;
      st.phase = s.phase;
      if (s.phase === 'opening' && prev !== 'opening') { st.ready = 0; st.ended = false; st.error = null; fire('loadstart'); }
      if (s.width !== st.w || s.height !== st.h) { st.w = s.width; st.h = s.height; if (st.ready >= 1) fire('resize'); }
      if (!(s.duration === st.duration || (isNaN(s.duration) && isNaN(st.duration)))) { st.duration = s.duration; fire('durationchange'); }
      if (st.ready < 1 && /^(ready|playing|paused|seeking)$/.test(s.phase)) {
        st.ready = 1; fire('loadedmetadata');
        st.ready = 4; fire('loadeddata'); fire('canplay'); fire('canplaythrough');
      }
      if (st.seeking && s.phase !== 'seeking') {
        // The time asked for, as browsers report it: the player resumes at the keyframe before it and
        // reports positions behind it for a moment, which are not shown (time does not go back).
        st.seeking = false; st.holdUntil = native.now() + 3000; fire('seeked'); fire('timeupdate');
      } else if (!st.seeking && st.holdUntil > native.now() && s.position < st.time && s.phase === 'playing') {
        // still behind the target
      } else if (!st.seeking && s.position !== st.time && s.phase !== 'opening') {
        st.holdUntil = 0;
        st.time = s.position;
        const now = native.now();
        if (now - st.lastUpdate >= 250) { st.lastUpdate = now; fire('timeupdate'); }
      }
      if (s.phase === 'playing' && s.buffering && !st.waiting) { st.waiting = true; fire('waiting'); }
      if (s.phase === 'playing' && !s.buffering && (prev !== 'playing' || st.waiting)) {
        st.waiting = false;
        if (st.paused) { st.paused = false; fire('play'); }
        fire('playing');
      }
      if (s.phase === 'paused' && prev === 'playing' && !st.paused) { st.paused = true; fire('pause'); }
      if (s.phase === 'ended' && !st.ended) {
        if (el.loop) native.mediaCommand(el, 'play');  // from the start, when at the end
        else {
          st.ended = true;
          const d = el.duration;  // the end is the duration, as in a browser (a MediaSource's is the page's)
          if (d > 0 && isFinite(d)) st.time = d;
          if (!st.paused) { st.paused = true; fire('pause'); }
          fire('timeupdate'); fire('ended');
        }
      }
      if (s.phase === 'error' && prev !== 'error') {
        st.error = { code: 4, message: s.error, MEDIA_ERR_ABORTED: 1, MEDIA_ERR_NETWORK: 2, MEDIA_ERR_DECODE: 3, MEDIA_ERR_SRC_NOT_SUPPORTED: 4 };
        fire('error');
      }
    };
  };
  let mediaReport = () => {};
  const HTMLMediaElement = sub('HTMLMediaElement', HTMLElement);
  media(HTMLMediaElement.prototype);
  for (const [name, tag] of [['HTMLVideoElement', 'video'], ['HTMLAudioElement', 'audio']]) {
    const C = sub(name, HTMLMediaElement);
    byTag.set(tag, C.prototype);
    if (tag === 'video') {
      reflect(C.prototype, 'poster', 'poster', 'url'); reflect(C.prototype, 'width', 'width', 'int'); reflect(C.prototype, 'height', 'height', 'int');
      define(C.prototype, 'videoWidth', function () { return native.mediaHost ? (this._media ? this._media.w : 0) : 1280; });
      define(C.prototype, 'videoHeight', function () { return native.mediaHost ? (this._media ? this._media.h : 0) : 720; });
      value(C.prototype, 'getVideoPlaybackQuality', () => ({ droppedVideoFrames: 0, totalVideoFrames: 0 }));
      value(C.prototype, 'requestPictureInPicture', () => Promise.reject(new Error('not supported')));
    }
  }
  const HTMLUnknownElement = sub('HTMLUnknownElement', HTMLElement);
  const SVGElement = sub('SVGElement', Element);
  const MathMLElement = sub('MathMLElement', Element);
  const svgTags = new Map();  // by lower-case names

  // --- <canvas>: the 2D context. Its drawing is native (canvas.hpp); here are the canvases, the images drawn
  // on them and what may be read back. No WebGL: getContext gives null for it, as where there is none.
  const canvasProto = native.canvas.contextProto, canvasRaw = {};
  for (const [from, names] of [[canvasProto, '_roundRect _setTransform _getTransform _measure _setDash _draw _get _put _pattern _size _png'],
    [native.canvas.pathProto, '_addPath'], [native.canvas.patternProto, '_setTransform']]) {
    for (const k of names.split(' ')) { canvasRaw[from === canvasProto ? k : 'path' + k] = from[k]; delete from[k]; }
  }
  delete native.canvas.pathProto._roundRect;
  const canvasClass = (name, proto, make) => {
    const C = { [name]: function (...args) { if (!new.target || !make) throw new TypeError(new.target ? 'Illegal constructor' : `Failed to construct '${name}': Please use the 'new' operator.`); return make(...args); } }[name];
    C.prototype = proto;
    value(proto, 'constructor', C);
    Object.defineProperty(proto, Symbol.toStringTag, { value: name, configurable: true });
    return C;
  };
  const CanvasRenderingContext2D = canvasClass('CanvasRenderingContext2D', canvasProto);
  const CanvasGradient = canvasClass('CanvasGradient', native.canvas.gradientProto);
  const CanvasPattern = canvasClass('CanvasPattern', native.canvas.patternProto);
  const Path2D = canvasClass('Path2D', native.canvas.pathProto, (d) => native.canvas.path(d));
  class TextMetrics {}
  class DOMPoint {
    constructor(x = 0, y = 0, z = 0, w = 1) { this.x = +x; this.y = +y; this.z = +z; this.w = +w; }
    static fromPoint(p = {}) { return new DOMPoint(p.x, p.y, p.z, p.w); }
    matrixTransform(m) { return DOMMatrix.fromMatrix(m).transformPoint(this); }
    toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
  }
  // Two dimensions only.
  class DOMMatrix {
    constructor(init) {
      let v = [1, 0, 0, 1, 0, 0];
      if (typeof init === 'string') {
        const bad = () => { throw new DOMException(`Failed to construct 'DOMMatrix': Failed to parse '${init}'.`, 'SyntaxError'); };
        const angle = (s) => { const u = /^([-+.\de]+)(deg|rad|grad|turn)?$/.exec(s); if (!u || (!u[2] && +u[1])) bad(); return u[1] * { deg: 1, rad: 180 / Math.PI, grad: 0.9, turn: 360 }[u[2] || 'deg']; };
        const length = (s) => { const u = /^([-+.\de]+)(px)?$/.exec(s); if (!u || (!u[2] && +u[1])) bad(); return +u[1]; };
        const all = init.trim(), did = new DOMMatrix();
        if (all && all !== 'none' && all.replace(/([\w]+)\(([^)]*)\)/g, (_, name, args) => {
          const a = args.trim().split(/\s*,\s*|\s+/);
          switch (name) {
            case 'matrix': if (a.length !== 6 || a.some((x) => x === '' || isNaN(x))) bad(); did.multiplySelf(new DOMMatrix(a)); break;
            case 'matrix3d': if (a.length !== 16 || a.some((x) => x === '' || isNaN(x))) bad(); did.multiplySelf(new DOMMatrix(a)); break;
            case 'translate': case 'translate3d': did.translateSelf(length(a[0]), a[1] ? length(a[1]) : 0); break;
            case 'translateX': did.translateSelf(length(a[0]), 0); break;
            case 'translateY': did.translateSelf(0, length(a[0])); break;
            case 'scale': case 'scale3d': did.scaleSelf(+a[0], +(a[1] ?? a[0])); break;
            case 'scaleX': did.scaleSelf(+a[0], 1); break;
            case 'scaleY': did.scaleSelf(1, +a[0]); break;
            case 'rotate': case 'rotateZ': did.rotateSelf(angle(a[0])); break;
            case 'skew': did.multiplySelf({ b: a[1] ? Math.tan(angle(a[1]) * Math.PI / 180) : 0, c: Math.tan(angle(a[0]) * Math.PI / 180) }); break;
            case 'skewX': did.skewXSelf(angle(a[0])); break;
            case 'skewY': did.skewYSelf(angle(a[0])); break;
            case 'translateZ': case 'scaleZ': case 'perspective': break;
            default: bad();
          }
          return '';
        }).trim()) bad();
        v = [did.a, did.b, did.c, did.d, did.e, did.f];
      } else if (init && typeof init[Symbol.iterator] === 'function') {
        v = Array.from(init, Number);
        if (v.length === 16) v = [v[0], v[1], v[4], v[5], v[12], v[13]];
        if (v.length !== 6) throw new TypeError("Failed to construct 'DOMMatrix': The sequence must contain 6 elements for a 2D matrix or 16 elements for a 3D matrix.");
      }
      [this.a, this.b, this.c, this.d, this.e, this.f] = v;
    }
    static fromMatrix(m = {}) {
      return new DOMMatrix([m.a ?? m.m11 ?? 1, m.b ?? m.m12 ?? 0, m.c ?? m.m21 ?? 0, m.d ?? m.m22 ?? 1, m.e ?? m.m41 ?? 0, m.f ?? m.m42 ?? 0]);
    }
    static fromFloat32Array(a) { return new DOMMatrix(a); }
    static fromFloat64Array(a) { return new DOMMatrix(a); }
    get is2D() { return true; }
    get isIdentity() { return this.a === 1 && this.b === 0 && this.c === 0 && this.d === 1 && this.e === 0 && this.f === 0; }
    multiplySelf(o) {
      const { a, b, c, d, e, f } = this; o = DOMMatrix.fromMatrix(o);
      this.a = a * o.a + c * o.b; this.b = b * o.a + d * o.b; this.c = a * o.c + c * o.d; this.d = b * o.c + d * o.d;
      this.e = a * o.e + c * o.f + e; this.f = b * o.e + d * o.f + f;
      return this;
    }
    preMultiplySelf(o) { const m = DOMMatrix.fromMatrix(o).multiplySelf(this); return Object.assign(this, m); }
    translateSelf(x = 0, y = 0) { return this.multiplySelf({ e: +x, f: +y }); }
    scaleSelf(x = 1, y = x, z = 1, ox = 0, oy = 0) { return this.translateSelf(ox, oy).multiplySelf({ a: +x, d: +y }).translateSelf(-ox, -oy); }
    rotateSelf(deg = 0, y, z) { const r = (z ?? deg) * Math.PI / 180, s = Math.sin(r), k = Math.cos(r); return this.multiplySelf({ a: k, b: s, c: -s, d: k }); }
    skewXSelf(deg = 0) { return this.multiplySelf({ c: Math.tan(deg * Math.PI / 180) }); }
    skewYSelf(deg = 0) { return this.multiplySelf({ b: Math.tan(deg * Math.PI / 180) }); }
    invertSelf() {
      const { a, b, c, d, e, f } = this, k = a * d - b * c;
      if (!k) { this.a = this.b = this.c = this.d = this.e = this.f = NaN; return this; }
      this.a = d / k; this.b = -b / k; this.c = -c / k; this.d = a / k; this.e = (c * f - d * e) / k; this.f = (b * e - a * f) / k;
      return this;
    }
    transformPoint(p = {}) { const x = p.x ?? 0, y = p.y ?? 0; return new DOMPoint(this.a * x + this.c * y + this.e, this.b * x + this.d * y + this.f); }
    toFloat32Array() { return new Float32Array(this._all()); }
    toFloat64Array() { return new Float64Array(this._all()); }
    toString() { return `matrix(${this.a}, ${this.b}, ${this.c}, ${this.d}, ${this.e}, ${this.f})`; }
  }
  value(DOMMatrix.prototype, '_all', function () { return [this.a, this.b, 0, 0, this.c, this.d, 0, 0, 0, 0, 1, 0, this.e, this.f, 0, 1]; });
  for (const [k, self] of [['multiply', 'multiplySelf'], ['translate', 'translateSelf'], ['scale', 'scaleSelf'], ['rotate', 'rotateSelf'], ['skewX', 'skewXSelf'], ['skewY', 'skewYSelf'], ['inverse', 'invertSelf']]) {
    value(DOMMatrix.prototype, k, function (...args) { return DOMMatrix.fromMatrix(this)[self](...args); });
  }
  [['m11', 'a'], ['m12', 'b'], ['m21', 'c'], ['m22', 'd'], ['m41', 'e'], ['m42', 'f']].forEach(([k, as]) => define(DOMMatrix.prototype, k, function () { return this[as]; }, function (v) { this[as] = +v; }));
  class ImageData {
    constructor(a, b, c) {
      if (arguments.length < 2) throw new TypeError(`Failed to construct 'ImageData': 2 arguments required, but only ${arguments.length} present.`);
      const given = typeof a === 'object' && a !== null;
      const width = (given ? b : a) >>> 0;
      let height = (given ? c : b) >>> 0;
      if (!width || (!given && !height)) throw new DOMException("Failed to construct 'ImageData': The source width or height is zero or not a number.", 'IndexSizeError');
      if (given) {
        if (a.length % (4 * width)) throw new DOMException("Failed to construct 'ImageData': The input data length is not a multiple of (4 * width).", 'IndexSizeError');
        if (c !== undefined && height * width * 4 !== a.length) throw new DOMException("Failed to construct 'ImageData': The input data length is not equal to (4 * width * height).", 'IndexSizeError');
        height = a.length / (4 * width);
      }
      const data = given ? a : new Uint8ClampedArray(width * height * 4);
      for (const [k, v] of [['width', width], ['height', height], ['data', data], ['colorSpace', 'srgb']]) Object.defineProperty(this, k, { value: v, enumerable: true });
    }
  }

  const surfaces = new WeakMap();  // a <canvas>, OffscreenCanvas or ImageBitmap -> its context
  const contextInfo = new WeakMap();  // a context -> { canvas, tainted, settings }
  const canvasSize = (el, name, other) => {
    if (!(el instanceof HTMLElement)) return el['_' + name];
    const m = /^\s*\+?(\d+)/.exec(el.getAttribute(name) ?? '');
    return m && +m[1] <= 0x7fffffff ? +m[1] : other;
  };
  const canvasWidth = (el) => canvasSize(el, 'width', 300), canvasHeight = (el) => canvasSize(el, 'height', 150);
  function contextFor(el, options) {
    let c = surfaces.get(el);
    if (c) return c;
    c = native.canvas.context(canvasWidth(el), canvasHeight(el), options?.alpha === false);
    surfaces.set(el, c);
    if (el instanceof HTMLElement) native.setCanvas(el, c);
    contextInfo.set(c, { canvas: el, tainted: false, settings: { alpha: options?.alpha !== false, colorSpace: 'srgb', desynchronized: false, willReadFrequently: !!options?.willReadFrequently } });
    return c;
  }
  // Its size was set, also to what it was: it is empty again, and its state new.
  const canvasSized = (el) => {
    const c = surfaces.get(el);
    if (!c) return;
    canvasRaw._size.call(c, canvasWidth(el), canvasHeight(el));
    contextInfo.get(c).tainted = false;
  };
  const checkClean = (c, what) => { if (c && contextInfo.get(c).tainted) throw new DOMException(`Failed to execute '${what}': ${/get/.test(what) ? 'The canvas has been tainted by cross-origin data.' : 'Tainted canvases may not be exported.'}`, 'SecurityError'); };
  const canvasPng = (el, what) => {
    checkClean(surfaces.get(el), what);
    return canvasWidth(el) && canvasHeight(el) ? new Uint8Array(canvasRaw._png.call(contextFor(el))) : null;
  };
  html('HTMLCanvasElement', ['canvas'], (p) => {
    for (const [name, size] of [['width', canvasWidth], ['height', canvasHeight]]) {
      define(p, name, function () { return size(this); }, function (v) {
        const s = String(v >>> 0);
        if (this.getAttribute(name) === s) canvasSized(this);  // many pages clear theirs so: nothing to lay out again
        else this.setAttribute(name, s);
      });
    }
    value(p, 'getContext', function (type, options) {
      if (type !== '2d' || this._offscreen) return null;
      return contextFor(this, options);
    });
    value(p, 'toDataURL', function () {
      const png = canvasPng(this, "toDataURL' on 'HTMLCanvasElement");
      return png ? 'data:image/png;base64,' + base64Of(png) : 'data:,';
    });
    value(p, 'toBlob', function (done) {
      if (typeof done !== 'function') throw new TypeError("Failed to execute 'toBlob' on 'HTMLCanvasElement': parameter 1 is not of type 'Function'.");
      const png = canvasPng(this, "toBlob' on 'HTMLCanvasElement");
      G.setTimeout(() => done(png && new Blob([png], { type: 'image/png' })), 0);
    });
    value(p, 'transferControlToOffscreen', function () {
      if (surfaces.has(this)) throw new DOMException("Failed to execute 'transferControlToOffscreen' on 'HTMLCanvasElement': Cannot transfer control from a canvas that has a rendering context.", 'InvalidStateError');
      const off = new OffscreenCanvas(canvasWidth(this), canvasHeight(this));
      const c = contextFor(off);
      surfaces.set(this, c); value(this, '_offscreen', true);
      native.setCanvas(this, c);
      return off;
    });
  });
  const base64Of = (bytes) => {
    let s = '';
    for (let i = 0; i < bytes.length; i += 8192) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192));
    return native.btoa(s);
  };
  class OffscreenCanvas extends EventTarget {
    constructor(width, height) { super(); value(this, '_width', width >>> 0); value(this, '_height', height >>> 0); }
    get width() { return this._width; }
    set width(v) { this._width = v >>> 0; canvasSized(this); }
    get height() { return this._height; }
    set height(v) { this._height = v >>> 0; canvasSized(this); }
    getContext(type, options) { return type === '2d' ? contextFor(this, options) : null; }
    convertToBlob() {
      try {
        const png = canvasPng(this, "convertToBlob' on 'OffscreenCanvas");
        return png ? Promise.resolve(new Blob([png], { type: 'image/png' })) : Promise.reject(new DOMException('The size of the canvas is zero.', 'IndexSizeError'));
      } catch (e) { return Promise.reject(e); }
    }
    transferToImageBitmap() {
      const b = bitmapOf(this, 0, 0, this._width, this._height);
      canvasRaw._size.call(contextFor(this), this._width, this._height);
      return b;
    }
  }
  class ImageBitmap {
    constructor() { throw new TypeError('Illegal constructor'); }
    get width() { return this._width; }
    get height() { return this._height; }
    close() { this._width = this._height = 0; surfaces.delete(this); }
  }
  // What an image draws: { from (a context or an address), w, h, clean }; null: nothing yet.
  function drawable(img, what) {
    if (img instanceof HTMLImageElement) {
      const st = imageState(img);
      if (!st.complete || !st.url) return null;
      if (!st.ok) throw new DOMException(`Failed to execute '${what}': The HTMLImageElement provided is in the 'broken' state.`, 'InvalidStateError');
      return st.w && st.h ? { from: st.url, w: st.w, h: st.h, clean: st.clean } : null;
    }
    if (img instanceof HTMLCanvasElement || img instanceof OffscreenCanvas) {
      const w = canvasWidth(img), h = canvasHeight(img);
      if (!w || !h) throw new DOMException(`Failed to execute '${what}': The image argument is a canvas element with a width or height of 0.`, 'InvalidStateError');
      const from = surfaces.get(img);
      return from ? { from, w, h, clean: !contextInfo.get(from).tainted } : null;
    }
    if (img instanceof ImageBitmap) {
      const from = surfaces.get(img);
      if (!from) throw new DOMException(`Failed to execute '${what}': The image source is detached.`, 'InvalidStateError');
      return { from, w: img.width, h: img.height, clean: !contextInfo.get(from).tainted };
    }
    if (img instanceof HTMLVideoElement) return null;  // its pictures are the player's: they do not come through here
    throw new TypeError(`Failed to execute '${what}': The provided value is not of type '(CSSImageValue or HTMLCanvasElement or HTMLImageElement or HTMLVideoElement or ImageBitmap or OffscreenCanvas or SVGImageElement or VideoFrame)'.`);
  }
  const drawFrom = (c, s, sx, sy, sw, sh, dx, dy, dw, dh) => {
    if (canvasRaw._draw.call(c, s.from, s.w, sx, sy, sw, sh, dx, dy, dw, dh) && !s.clean) contextInfo.get(c).tainted = true;
  };
  function bitmapOf(source, x, y, w, h, options = {}) {
    const what = "createImageBitmap' on 'Window";
    if (w < 0) { x += w; w = -w; }
    if (h < 0) { y += h; h = -h; }
    const b = Object.create(ImageBitmap.prototype);
    value(b, '_width', options.resizeWidth || (options.resizeHeight ? Math.round(w * options.resizeHeight / h) : w));
    value(b, '_height', options.resizeHeight || (options.resizeWidth ? Math.round(h * options.resizeWidth / w) : h));
    const c = native.canvas.context(b._width, b._height);
    surfaces.set(b, c);
    contextInfo.set(c, { canvas: null, tainted: false, settings: {} });
    if (options.imageOrientation === 'flipY') { c.translate(0, b._height); c.scale(1, -1); }
    const s = drawable(source, what);
    if (s) drawFrom(c, s, x, y, w, h, 0, 0, b._width, b._height);
    if (options.imageOrientation === 'flipY') canvasRaw._setTransform.call(c);
    return b;
  }
  async function createImageBitmap(source, ...rest) {
    if (!source || typeof source !== 'object') throw new TypeError("Failed to execute 'createImageBitmap' on 'Window': The provided value is not an image.");
    const part = typeof rest[0] === 'number' ? rest.splice(0, 4) : null, options = rest[0] || {};
    if (part && (!part[2] || !part[3])) throw new RangeError("Failed to execute 'createImageBitmap' on 'Window': The crop rect width or height is 0.");
    if (source instanceof ImageData) {
      const c = new OffscreenCanvas(source.width, source.height);
      c.getContext('2d').putImageData(source, 0, 0);
      source = c;
    } else if (source instanceof Blob) {
      const url = 'data:' + (source.type || 'application/octet-stream') + ';base64,' + base64Of(source._bytes);
      const loaded = await new Promise((done) => native.loadImage(url, (ok, w, h) => done(ok && w && h ? { url, w, h } : null)));
      if (!loaded) throw new DOMException('The source image could not be decoded.', 'InvalidStateError');
      const c = new OffscreenCanvas(loaded.w, loaded.h);
      drawFrom(c.getContext('2d'), { from: url, w: loaded.w, h: loaded.h, clean: true }, 0, 0, loaded.w, loaded.h, 0, 0, loaded.w, loaded.h);
      source = c;
    }
    const s = drawable(source, "createImageBitmap' on 'Window");
    if (!s) throw new DOMException('The source image could not be decoded.', 'InvalidStateError');
    return bitmapOf(source, ...(part || [0, 0, s.w, s.h]), options);
  }

  define(canvasProto, 'canvas', function () { return contextInfo.get(this)?.canvas ?? null; });
  const matrixArgs = (m) => { m = DOMMatrix.fromMatrix(m); return [m.a, m.b, m.c, m.d, m.e, m.f]; };
  const canvasMethods = {
    getContextAttributes() { return { ...contextInfo.get(this).settings }; },
    isContextLost() { return false; },
    drawFocusIfNeeded() {},
    setTransform(...m) { canvasRaw._setTransform.apply(this, m.length === 1 ? matrixArgs(m[0]) : m); },
    getTransform() { return new DOMMatrix(canvasRaw._getTransform.call(this)); },
    resetTransform() { canvasRaw._setTransform.call(this); },
    setLineDash(list) {
      if (!list || typeof list !== 'object') throw new TypeError("Failed to execute 'setLineDash' on 'CanvasRenderingContext2D': The provided value cannot be converted to a sequence.");
      canvasRaw._setDash.apply(this, Array.from(list));
    },
    measureText(text) {
      need(arguments, 1, 'measureText');
      text = String(text);
      // without fonts (nothing is drawn): about what letters take
      const m = canvasRaw._measure.call(this, text) || ((px) => [text.length * px / 2, 0, text.length * px / 2, px * 0.7, px * 0.2, px * 0.9, px * 0.2])(parseFloat(/([\d.]+)px/.exec(this.font)[1]));
      const out = Object.create(TextMetrics.prototype);
      ['width', 'actualBoundingBoxLeft', 'actualBoundingBoxRight', 'actualBoundingBoxAscent', 'actualBoundingBoxDescent', 'fontBoundingBoxAscent', 'fontBoundingBoxDescent'].forEach((k, i) => { out[k] = m[i]; });
      return out;
    },
    drawImage(img, ...a) {
      if (a.length < 2 || (a.length > 2 && a.length < 4) || (a.length > 4 && a.length < 8)) throw new TypeError("Failed to execute 'drawImage' on 'CanvasRenderingContext2D': Valid arities are: [3, 5, 9], but " + arguments.length + ' arguments provided.');
      const s = drawable(img, "drawImage' on 'CanvasRenderingContext2D");
      if (!s) return;
      if (a.length >= 8) drawFrom(this, s, ...a.slice(0, 8));
      else drawFrom(this, s, 0, 0, s.w, s.h, a[0], a[1], a.length >= 4 ? a[2] : s.w, a.length >= 4 ? a[3] : s.h);
    },
    createPattern(img, repeat) {
      const kind = repeat === null || repeat === '' ? 'repeat' : String(repeat);
      if (!/^(repeat|repeat-x|repeat-y|no-repeat)$/.test(kind)) throw new DOMException(`Failed to execute 'createPattern' on 'CanvasRenderingContext2D': The provided type ('${kind}') is not one of 'repeat', 'no-repeat', 'repeat-x', or 'repeat-y'.`, 'SyntaxError');
      const s = drawable(img, "createPattern' on 'CanvasRenderingContext2D");
      if (!s) return null;
      let from = s.from;
      if (typeof from === 'string') {  // at its own size, whatever its picture's is
        from = native.canvas.context(s.w, s.h);
        contextInfo.set(from, { canvas: null, tainted: false, settings: {} });
        drawFrom(from, s, 0, 0, s.w, s.h, 0, 0, s.w, s.h);
      }
      const p = canvasRaw._pattern.call(this, from, kind);
      if (p && !s.clean) taintedPaints.add(p);
      return p;
    },
    createImageData(w, h) {
      if (w instanceof ImageData) return new ImageData(w.width, w.height);
      if (!(w | 0) || !(h | 0)) throw new DOMException("Failed to execute 'createImageData' on 'CanvasRenderingContext2D': The source width or height is zero.", 'IndexSizeError');
      return new ImageData(Math.abs(w | 0), Math.abs(h | 0));
    },
    getImageData(x, y, w, h) {
      if (arguments.length < 4) throw tooFew("execute 'getImageData' on 'CanvasRenderingContext2D'", 4, arguments.length);
      checkClean(this, "getImageData' on 'CanvasRenderingContext2D");
      x |= 0; y |= 0; w |= 0; h |= 0;
      if (!w || !h) throw new DOMException(`Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The source ${w ? 'height' : 'width'} is 0.`, 'IndexSizeError');
      if (w < 0) { x += w; w = -w; }
      if (h < 0) { y += h; h = -h; }
      return new ImageData(new Uint8ClampedArray(canvasRaw._get.call(this, x, y, w, h)), w, h);
    },
    putImageData(data, x, y, dx = 0, dy = 0, dw = data.width, dh = data.height) {
      if (!(data instanceof ImageData)) throw new TypeError("Failed to execute 'putImageData' on 'CanvasRenderingContext2D': parameter 1 is not of type 'ImageData'.");
      canvasRaw._put.call(this, data.data, data.width, data.height, x | 0, y | 0, dx | 0, dy | 0, dw | 0, dh | 0);
    },
  };
  for (const k in canvasMethods) value(canvasProto, k, canvasMethods[k]);
  // One to four radii (numbers or points), from the top left, clockwise.
  const roundRect = function roundRect(x, y, w, h, radii = 0) {
    let r = (typeof radii === 'object' && radii !== null && typeof radii[Symbol.iterator] === 'function' ? Array.from(radii) : [radii]).map((v) => (typeof v === 'object' && v ? [+(v.x ?? 0), +(v.y ?? 0)] : [+v, +v]));
    if (r.length < 1 || r.length > 4) throw new RangeError(`Failed to execute 'roundRect': ${r.length} radii provided. Between one and four radii are necessary.`);
    r = r.length === 1 ? [r[0], r[0], r[0], r[0]] : r.length === 2 ? [r[0], r[1], r[0], r[1]] : r.length === 3 ? [r[0], r[1], r[2], r[1]] : r;
    canvasRaw._roundRect.call(this, x, y, w, h, ...r.flat());
  };
  value(canvasProto, 'roundRect', roundRect);
  value(Path2D.prototype, 'roundRect', roundRect);
  value(Path2D.prototype, 'addPath', function (path, m) { canvasRaw.path_addPath.call(this, path, ...(m ? matrixArgs(m) : [])); });
  value(CanvasPattern.prototype, 'setTransform', function (m) { canvasRaw.path_setTransform.call(this, ...matrixArgs(m)); });
  // Drawing with a pattern of another site's picture taints as drawing the picture does.
  const taintedPaints = new WeakSet();
  for (const k of ['fillStyle', 'strokeStyle']) {
    const d = Object.getOwnPropertyDescriptor(canvasProto, k);
    define(canvasProto, k, d.get, function (v) {
      if (typeof v === 'object' && v !== null && taintedPaints.has(v)) contextInfo.get(this).tainted = true;
      d.set.call(this, v);
    });
  }

  // Document
  const D = Document.prototype;
  define(D, 'URL', () => native.url());
  define(D, 'documentURI', () => native.url());
  define(D, 'baseURI', () => native.resolve('.') || native.url());
  define(D, 'location', () => location, (v) => { location.href = v; });
  define(D, 'cookie', () => native.getCookie(), (v) => native.setCookie(toStr(v)));
  define(D, 'referrer', () => native.referrer());
  define(D, 'domain', () => location.hostname, () => {});
  define(D, 'characterSet', () => 'UTF-8');
  define(D, 'charset', () => 'UTF-8');
  define(D, 'inputEncoding', () => 'UTF-8');
  define(D, 'contentType', () => 'text/html');
  define(D, 'compatMode', () => 'CSS1Compat');
  define(D, 'designMode', () => 'off', () => {});
  define(D, 'dir', () => '', () => {});
  define(D, 'visibilityState', () => 'visible');
  define(D, 'hidden', () => false);
  define(D, 'fullscreenElement', () => null);
  define(D, 'fullscreenEnabled', () => true);
  define(D, 'pointerLockElement', () => null);
  define(D, 'defaultView', () => G);
  define(D, 'currentScript', () => native.currentScript());
  define(D, 'readyState', () => readyState);
  define(D, 'activeElement', function () { return focusedEl && focusedEl.isConnected && focusedEl.ownerDocument === this ? focusedEl : this.body; });
  value(D, 'hasFocus', function () { return true; });
  define(D, 'scrollingElement', function () { return this.documentElement; });
  define(D, 'doctype', function () { const f = this.firstChild; return f && f.nodeType === 10 ? f : null; });
  define(D, 'title', function () { const t = this.querySelector('title'); return t ? t.textContent.trim() : ''; }, function (v) {
    let t = this.querySelector('title');
    if (!t && this.head) { t = this.createElement('title'); this.head.appendChild(t); }
    if (t) t.textContent = toStr(v);
  });
  // document.all: scripts tell null and undefined from other values by comparing with it.
  const everything = native.documentAll;
  Object.defineProperties(everything, {
    length: { get: () => document.querySelectorAll('*').length },
    item: { value: (i) => (/^\d+$/.test(String(i)) ? document.querySelectorAll('*')[i] || null : everything.namedItem(i)) },
    namedItem: { value: (n) => document.getElementById(n) || [...document.querySelectorAll('[name]')].find((e) => e.getAttribute('name') === String(n)) || null },
    [Symbol.iterator]: { value: () => document.querySelectorAll('*')[Symbol.iterator]() } });
  define(D, 'all', () => everything);
  for (const [prop, sel] of [['scripts', 'script'], ['images', 'img'], ['links', 'a[href],area[href]'], ['forms', 'form'], ['embeds', 'embed'], ['plugins', 'embed'], ['anchors', 'a[name]']]) {
    define(D, prop, function () { return liveOf(() => this._querySelectorAll(sel)); });
  }
  value(D, 'getElementsByName', function (n) { n = `[name="${String(n).replace(/["\\]/g, '\\$&')}"]`; return liveOf(() => this._querySelectorAll(n), 'NodeList'); });
  value(D, 'writeln', function (...s) { this.write(...s, '\n'); });
  value(D, 'open', function () { return this; });
  value(D, 'close', function () {});
  value(D, 'hasFocus', () => true);
  value(D, 'execCommand', () => false);
  value(D, 'queryCommandSupported', () => false);
  // Without a layout: the body. (Of several one over the other only the one on top is known, and what it is in.)
  value(D, 'elementFromPoint', function (x, y) {
    x = +x; y = +y;
    if (!native.drawn) return this.body;
    if (!(x >= 0 && y >= 0 && x < G.innerWidth && y < G.innerHeight)) return null;
    return native.elementAt(x, y) || this.documentElement;
  });
  value(D, 'elementsFromPoint', function (x, y) { const all = []; for (let e = this.elementFromPoint(x, y); e; e = e.parentElement) all.push(e); return all; });
  value(D, 'exitFullscreen', () => Promise.resolve());
  value(D, 'getSelection', () => G.getSelection());
  value(D, 'createElementNS', function (ns, name) {
    name = String(name); ns = ns === null || ns === undefined ? '' : String(ns);
    return ns === 'http://www.w3.org/1999/xhtml' ? this.createElement(name.replace(/^.*:/, '')) : rawCreateElement.call(document, name, ns);
  });
  value(D, 'createEvent', (type) => {
    const t = String(type).toLowerCase();
    const C = t.startsWith('custom') ? CustomEvent : t.startsWith('mouse') ? MouseEvent : t.startsWith('keyboard') ? KeyboardEvent : t.startsWith('message') ? MessageEvent : Event;
    return new C('');
  });
  // --- Ranges (DOM standard section 5): boundary points in tree order. Not live: a range keeps its
  // boundary points when the DOM changes later (browsers move them; scripts rarely rely on it).
  const nodeIndex = (n) => { let i = 0; for (let c = n.parentNode.firstChild; c !== n; c = c.nextSibling) i++; return i; };
  const isCharData = (n) => n instanceof CharacterData;
  const nodeLength = (n) => (n instanceof DocumentType ? 0 : isCharData(n) ? n.data.length : n.childNodes.length);
  const chain = (n) => { const a = []; for (; n; n = n.parentNode) a.unshift(n); return a; };
  const rootOf = (n) => { while (n.parentNode) n = n.parentNode; return n; };
  const inclusiveAncestor = (a, n) => { for (; n; n = n.parentNode) if (n === a) return true; return false; };
  // -1: a precedes b in tree order, 1: follows, 0: same node; NaN: different trees.
  const treeOrder = (a, b) => {
    if (a === b) return 0;
    const ca = chain(a), cb = chain(b);
    if (ca[0] !== cb[0]) return NaN;
    let i = 0;
    while (i < ca.length && i < cb.length && ca[i] === cb[i]) i++;
    if (i === ca.length) return -1;  // a is an ancestor of b
    if (i === cb.length) return 1;
    return nodeIndex(ca[i]) < nodeIndex(cb[i]) ? -1 : 1;
  };
  // The position of boundary point (na, oa) relative to (nb, ob): -1 before, 0 equal, 1 after.
  const pointPosition = (na, oa, nb, ob) => {
    if (na === nb) return oa === ob ? 0 : oa < ob ? -1 : 1;
    if (treeOrder(na, nb) > 0) return -pointPosition(nb, ob, na, oa);
    if (inclusiveAncestor(na, nb)) {
      let c = nb;
      while (c.parentNode !== na) c = c.parentNode;
      if (nodeIndex(c) < oa) return 1;
    }
    return -1;
  };
  value(Node.prototype, 'compareDocumentPosition', function (other) {
    if (other === this) return 0;
    const order = treeOrder(this, other);
    if (Number.isNaN(order)) return 1 | 32 | 4;  // disconnected, implementation-specific, following
    if (inclusiveAncestor(other, this)) return 8 | 2;
    if (inclusiveAncestor(this, other)) return 16 | 4;
    return order > 0 ? 2 : 4;
  });
  const checkOffset = (n, o) => {
    if (n instanceof DocumentType) throw new DOMException('The node is a doctype.', 'InvalidNodeTypeError');
    if (o > nodeLength(n)) throw new DOMException('The offset ' + o + ' is larger than the node\'s length.', 'IndexSizeError');
  };
  value(CharacterData.prototype, 'substringData', function (off, count) {
    const d = this.data; off >>>= 0; count >>>= 0;
    if (off > d.length) throw new DOMException('The offset is out of range.', 'IndexSizeError');
    return d.substr(off, count);
  });
  value(CharacterData.prototype, 'replaceData', function (off, count, s) {
    const d = this.data; off >>>= 0; count >>>= 0;
    if (off > d.length) throw new DOMException('The offset is out of range.', 'IndexSizeError');
    this.data = d.slice(0, off) + String(s) + d.slice(off + count);
  });
  value(CharacterData.prototype, 'appendData', function (s) { this.data += String(s); });
  value(CharacterData.prototype, 'insertData', function (off, s) { this.replaceData(off, 0, s); });
  value(CharacterData.prototype, 'deleteData', function (off, count) { this.replaceData(off, count, ''); });
  value(Text.prototype, 'splitText', function (off) {
    off >>>= 0;
    const d = this.data;
    if (off > d.length) throw new DOMException('The offset is out of range.', 'IndexSizeError');
    const rest = (this.ownerDocument || document).createTextNode(d.slice(off));
    if (this.parentNode) this.parentNode.insertBefore(rest, this.nextSibling);
    this.data = d.slice(0, off);
    return rest;
  });
  value(Node.prototype, 'normalize', function () {
    for (let c = this.firstChild; c;) {
      const next = c.nextSibling;
      if (c instanceof Text && !(c instanceof G.CDATASection)) {
        if (c.data === '') { c.remove(); c = next; continue; }
        let s = c.data;
        while (c.nextSibling instanceof Text && !(c.nextSibling instanceof G.CDATASection)) { s += c.nextSibling.data; c.nextSibling.remove(); }
        if (s !== c.data) c.data = s;
        c = c.nextSibling;
        continue;
      }
      c.normalize();
      c = next;
    }
  });
  // The nodes after n in tree order, up to (not into) the end of root.
  const nextInTree = (n, root) => {
    if (n.firstChild) return n.firstChild;
    for (; n && n !== root; n = n.parentNode) if (n.nextSibling) return n.nextSibling;
    return null;
  };

  class AbstractRange {
    get startContainer() { return this._sc; }
    get startOffset() { return this._so; }
    get endContainer() { return this._ec; }
    get endOffset() { return this._eo; }
    get collapsed() { return this._sc === this._ec && this._so === this._eo; }
  }
  class StaticRange extends AbstractRange {
    constructor(init) {
      super();
      if (!init || !(init.startContainer instanceof Node) || !(init.endContainer instanceof Node)) throw new TypeError('StaticRange: containers must be nodes');
      for (const n of [init.startContainer, init.endContainer]) {
        if (n instanceof DocumentType || (G.Attr && n instanceof G.Attr)) throw new DOMException('The container cannot be a doctype or an attribute.', 'InvalidNodeTypeError');
      }
      this._sc = init.startContainer; this._so = init.startOffset >>> 0;
      this._ec = init.endContainer; this._eo = init.endOffset >>> 0;
    }
  }
  class Range extends AbstractRange {
    constructor() { super(); this._sc = this._ec = document; this._so = this._eo = 0; }
    get commonAncestorContainer() {
      let c = this._sc;
      while (!inclusiveAncestor(c, this._ec)) c = c.parentNode;
      return c;
    }
    setStart(n, o) {
      o >>>= 0; checkOffset(n, o);
      this._sc = n; this._so = o;
      if (rootOf(n) !== rootOf(this._ec) || pointPosition(n, o, this._ec, this._eo) > 0) { this._ec = n; this._eo = o; }
    }
    setEnd(n, o) {
      o >>>= 0; checkOffset(n, o);
      this._ec = n; this._eo = o;
      if (rootOf(n) !== rootOf(this._sc) || pointPosition(n, o, this._sc, this._so) < 0) { this._sc = n; this._so = o; }
    }
    _parentOf(n) {
      if (!n.parentNode) throw new DOMException('The node has no parent.', 'InvalidNodeTypeError');
      return n.parentNode;
    }
    setStartBefore(n) { this.setStart(this._parentOf(n), nodeIndex(n)); }
    setStartAfter(n) { this.setStart(this._parentOf(n), nodeIndex(n) + 1); }
    setEndBefore(n) { this.setEnd(this._parentOf(n), nodeIndex(n)); }
    setEndAfter(n) { this.setEnd(this._parentOf(n), nodeIndex(n) + 1); }
    collapse(toStart = false) {
      if (toStart) { this._ec = this._sc; this._eo = this._so; } else { this._sc = this._ec; this._so = this._eo; }
    }
    selectNode(n) {
      const p = this._parentOf(n), i = nodeIndex(n);
      this._sc = this._ec = p; this._so = i; this._eo = i + 1;
    }
    selectNodeContents(n) {
      if (n instanceof DocumentType) throw new DOMException('The node is a doctype.', 'InvalidNodeTypeError');
      this._sc = this._ec = n; this._so = 0; this._eo = nodeLength(n);
    }
    compareBoundaryPoints(how, src) {
      if (![0, 1, 2, 3].includes(how)) throw new DOMException('Invalid comparison.', 'NotSupportedError');
      if (rootOf(this._sc) !== rootOf(src._sc)) throw new DOMException('The ranges are in different trees.', 'WrongDocumentError');
      const [tn, to] = how === 0 || how === 3 ? [this._sc, this._so] : [this._ec, this._eo];
      const [sn, so] = how === 0 || how === 1 ? [src._sc, src._so] : [src._ec, src._eo];
      // START_TO_START 0, START_TO_END 1, END_TO_END 2, END_TO_START 3: this range's first-named point.
      return how === 1 ? pointPosition(this._ec, this._eo, src._sc, src._so)
        : how === 3 ? pointPosition(this._sc, this._so, src._ec, src._eo)
        : pointPosition(tn, to, sn, so);
    }
    comparePoint(n, o) {
      if (rootOf(n) !== rootOf(this._sc)) throw new DOMException('The node is in another tree.', 'WrongDocumentError');
      o >>>= 0; checkOffset(n, o);
      if (pointPosition(n, o, this._sc, this._so) < 0) return -1;
      if (pointPosition(n, o, this._ec, this._eo) > 0) return 1;
      return 0;
    }
    isPointInRange(n, o) {
      if (rootOf(n) !== rootOf(this._sc)) return false;
      o >>>= 0; checkOffset(n, o);
      return pointPosition(n, o, this._sc, this._so) >= 0 && pointPosition(n, o, this._ec, this._eo) <= 0;
    }
    intersectsNode(n) {
      if (rootOf(n) !== rootOf(this._sc)) return false;
      const p = n.parentNode;
      if (!p) return true;
      const i = nodeIndex(n);
      return pointPosition(p, i, this._ec, this._eo) < 0 && pointPosition(p, i + 1, this._sc, this._so) > 0;
    }
    _contains(n) {
      return rootOf(n) === rootOf(this._sc) && pointPosition(n, 0, this._sc, this._so) > 0 && pointPosition(n, nodeLength(n), this._ec, this._eo) < 0;
    }
    // clone: copies; extract: moves the contents out and collapses the range (deleteContents discards them).
    _contents(mode) {
      const doc = this._sc.ownerDocument || this._sc;
      const frag = doc.createDocumentFragment();
      if (this.collapsed) return frag;
      const sc = this._sc, so = this._so, ec = this._ec, eo = this._eo;
      if (sc === ec && isCharData(sc)) {
        const c = sc.cloneNode(false);
        c.data = sc.substringData(so, eo - so);
        frag.appendChild(c);
        if (mode !== 'clone') { sc.replaceData(so, eo - so, ''); this._eo = so; }
        return frag;
      }
      let common = sc;
      while (!inclusiveAncestor(common, ec)) common = common.parentNode;
      let firstPartial = null, lastPartial = null;
      if (!inclusiveAncestor(sc, ec)) { firstPartial = sc; while (firstPartial.parentNode !== common) firstPartial = firstPartial.parentNode; }
      if (!inclusiveAncestor(ec, sc)) { lastPartial = ec; while (lastPartial.parentNode !== common) lastPartial = lastPartial.parentNode; }
      const contained = [];
      for (let c = common.firstChild; c; c = c.nextSibling) if (this._contains(c)) contained.push(c);
      if (contained.some((c) => c instanceof DocumentType)) throw new DOMException('A doctype cannot be moved.', 'HierarchyRequestError');
      let newNode = sc, newOffset = so;
      if (!inclusiveAncestor(sc, ec)) {
        let ref = sc;
        while (ref.parentNode && !inclusiveAncestor(ref.parentNode, ec)) ref = ref.parentNode;
        newNode = ref.parentNode; newOffset = nodeIndex(ref) + 1;
      }
      const partial = (node, from, to, sub) => {
        if (isCharData(node)) {
          const c = node.cloneNode(false);
          c.data = node.substringData(from, to - from);
          frag.appendChild(c);
          if (mode !== 'clone') node.replaceData(from, to - from, '');
        } else {
          const c = node.cloneNode(false);
          frag.appendChild(c);
          c.appendChild(sub._contents(mode));
        }
      };
      if (firstPartial) {
        const sub = new Range(); sub._sc = sc; sub._so = so; sub._ec = firstPartial; sub._eo = nodeLength(firstPartial);
        partial(firstPartial, so, nodeLength(sc), sub);
      }
      for (const c of contained) frag.appendChild(mode === 'clone' ? c.cloneNode(true) : c);
      if (lastPartial) {
        const sub = new Range(); sub._sc = lastPartial; sub._so = 0; sub._ec = ec; sub._eo = eo;
        partial(lastPartial, 0, eo, sub);
      }
      if (mode !== 'clone') { this._sc = this._ec = newNode; this._so = this._eo = newOffset; }
      return frag;
    }
    cloneContents() { return this._contents('clone'); }
    extractContents() { return this._contents('extract'); }
    deleteContents() { this._contents('extract'); }
    insertNode(node) {
      const sc = this._sc, so = this._so;
      if (sc instanceof G.ProcessingInstruction || sc instanceof Comment || (sc instanceof Text && !sc.parentNode) || sc === node) {
        throw new DOMException('The node cannot be inserted here.', 'HierarchyRequestError');
      }
      let ref = sc instanceof Text ? sc : sc.childNodes[so] || null;
      const parent = ref ? ref.parentNode : sc;
      if (sc instanceof Text) {
        ref = sc.splitText(so);
        if (this._ec === sc && this._eo > so) { this._ec = ref; this._eo -= so; }
      }
      if (node === ref) ref = ref.nextSibling;
      if (node.parentNode) node.remove();
      let newOffset = ref ? nodeIndex(ref) : nodeLength(parent);
      newOffset += node instanceof DocumentFragment ? node.childNodes.length : 1;
      const wasCollapsed = this.collapsed;
      parent.insertBefore(node, ref);
      if (wasCollapsed) { this._ec = parent; this._eo = newOffset; }
    }
    surroundContents(newParent) {
      for (const end of [this._sc, this._ec]) {
        if (!(end instanceof Text) && !inclusiveAncestor(end, end === this._sc ? this._ec : this._sc) && this._sc !== this._ec) {
          throw new DOMException('The range partially contains a non-text node.', 'InvalidStateError');
        }
      }
      if (newParent instanceof Document || newParent instanceof DocumentType || newParent instanceof DocumentFragment) {
        throw new DOMException('Invalid new parent.', 'InvalidNodeTypeError');
      }
      const frag = this.extractContents();
      while (newParent.firstChild) newParent.removeChild(newParent.firstChild);
      this.insertNode(newParent);
      newParent.appendChild(frag);
      this.selectNode(newParent);
    }
    cloneRange() { const r = new Range(); r._sc = this._sc; r._so = this._so; r._ec = this._ec; r._eo = this._eo; return r; }
    detach() {}
    toString() {
      const sc = this._sc, ec = this._ec;
      if (sc === ec && sc instanceof Text) return sc.data.slice(this._so, this._eo);
      let s = sc instanceof Text ? sc.data.slice(this._so) : '';
      for (let n = nextInTree(sc, null); n; n = nextInTree(n, null)) {
        if (n === ec) break;
        if (n instanceof Text && this._contains(n)) s += n.data;
        if (pointPosition(n, 0, ec, this._eo) >= 0) break;
      }
      if (ec instanceof Text && ec !== sc) s += ec.data.slice(0, this._eo);
      return s;
    }
    createContextualFragment(markup) {
      let ctx = this._sc instanceof Element ? this._sc : this._sc.parentNode;
      if (!(ctx instanceof Element) || ctx.localName === 'html') ctx = document.body;
      const holder = rawCreateElement.call(document, ctx ? ctx.localName : 'div');
      holder.innerHTML = String(markup);
      const frag = document.createDocumentFragment();
      while (holder.firstChild) frag.appendChild(holder.firstChild);
      return frag;
    }
    getBoundingClientRect() {
      let n = this.commonAncestorContainer;
      if (!(n instanceof Element)) n = n.parentNode instanceof Element ? n.parentNode : document.body;
      return rect(n);
    }
    getClientRects() { return [this.getBoundingClientRect()]; }
  }
  for (const [k, v] of [['START_TO_START', 0], ['START_TO_END', 1], ['END_TO_END', 2], ['END_TO_START', 3]]) {
    Object.defineProperty(Range, k, { value: v });
    Object.defineProperty(Range.prototype, k, { value: v });
  }
  G.AbstractRange = AbstractRange;
  G.StaticRange = StaticRange;
  G.Range = Range;
  value(D, 'createRange', () => new Range());

  // One selection per window, holding at most one range (as browsers do).
  class Selection {
    constructor() { this._r = null; }
    get rangeCount() { return this._r ? 1 : 0; }
    get anchorNode() { return this._r ? this._r.startContainer : null; }
    get anchorOffset() { return this._r ? this._r.startOffset : 0; }
    get focusNode() { return this._r ? this._r.endContainer : null; }
    get focusOffset() { return this._r ? this._r.endOffset : 0; }
    get isCollapsed() { return !this._r || this._r.collapsed; }
    get type() { return !this._r ? 'None' : this._r.collapsed ? 'Caret' : 'Range'; }
    getRangeAt(i) {
      if (i !== 0 || !this._r) throw new DOMException('The index is out of range.', 'IndexSizeError');
      return this._r;
    }
    addRange(r) { if (!this._r) this._r = r; }
    removeRange(r) { if (r === this._r) this._r = null; }
    removeAllRanges() { this._r = null; }
    empty() { this._r = null; }
    collapse(n, o = 0) { if (!n) { this._r = null; return; } const r = new Range(); r.setStart(n, o); this._r = r; }
    setPosition(n, o) { this.collapse(n, o); }
    collapseToStart() { if (this._r) { const r = this._r.cloneRange(); r.collapse(true); this._r = r; } }
    collapseToEnd() { if (this._r) { const r = this._r.cloneRange(); r.collapse(false); this._r = r; } }
    extend(n, o = 0) { if (this._r) this._r.setEnd(n, o); }
    setBaseAndExtent(a, ao, f, fo) { const r = new Range(); r.setStart(a, ao); r.setEnd(f, fo); this._r = r; }
    selectAllChildren(n) { const r = new Range(); r.selectNodeContents(n); this._r = r; }
    deleteFromDocument() { if (this._r) this._r.deleteContents(); }
    containsNode(n, partly = false) {
      if (!this._r) return false;
      return partly ? this._r.intersectsNode(n) : this._r._contains(n);
    }
    modify() {}
    toString() { return this._r ? this._r.toString() : ''; }
  }
  G.Selection = Selection;
  const theSelection = new Selection();
  value(D, 'importNode', (n, deep) => n.cloneNode(deep));
  value(D, 'adoptNode', (n) => n);
  // A new document: a detached <html> tree stands in (its nodes live in this document's memory, so they
  // can be moved into the page), with what pages use of a document. Never the page itself: scripts write
  // into these to test the parser (jQuery's support checks set its body's innerHTML).
  const detachedDocument = (markup, type) => {
    const holder = rawCreateElement.call(document, 'html');
    holder.innerHTML = String(markup);
    let head = holder.querySelector('head'), body = holder.querySelector('body');
    if (!head) { head = rawCreateElement.call(document, 'head'); holder.insertBefore(head, holder.firstChild); }
    if (!body) { body = rawCreateElement.call(document, 'body'); holder.appendChild(body); }
    // The document over it: what belongs to the page's own document (memory, events) stays with that one.
    const doc = Object.create(HTMLDocument.prototype);
    const own = (name, v) => Object.defineProperty(doc, name, typeof v === 'function' ? { value: v, configurable: true, writable: true } : { get: v.get, set: v.set || (() => {}), configurable: true });
    const drawing = type === 'image/svg+xml' ? body.querySelector('svg') : null;  // parsed as HTML is, but it is all there is
    const all = (sel) => (holder.matches(sel) ? [holder] : []).concat(Array.from(holder.querySelectorAll(sel)));
    const fixed = { nodeType: 9, nodeName: '#document', nodeValue: null, textContent: null, ownerDocument: null, parentNode: null, parentElement: null, nextSibling: null, previousSibling: null, isConnected: true,
      documentElement: drawing || holder, firstChild: drawing || holder, lastChild: drawing || holder, firstElementChild: drawing || holder, lastElementChild: drawing || holder, childElementCount: 1, defaultView: null, location: null, contentType: type || 'text/html',
      readyState: 'complete', URL: 'about:blank', documentURI: 'about:blank', compatMode: 'CSS1Compat', characterSet: 'UTF-8', charset: 'UTF-8', cookie: '', referrer: '', doctype: null, currentScript: null,
      activeElement: body, hidden: true, visibilityState: 'hidden', designMode: 'off' };
    for (const k in fixed) own(k, { get: () => fixed[k] });
    own('head', { get: () => holder.querySelector('head') });
    own('body', { get: () => holder.querySelector('body'), set: (b) => holder.querySelector('body').replaceWith(b) });
    for (const k of ['childNodes', 'children']) own(k, { get: () => listOf([drawing || holder]) });
    own('title', { get: () => { const t = holder.querySelector('title'); return t ? t.textContent.trim() : ''; }, set: (v) => { let t = holder.querySelector('title'); if (!t) t = doc.head.appendChild(document.createElement('title')); t.textContent = toStr(v); } });
    own('implementation', { get: () => document.implementation });
    own('baseURI', { get: () => { const b = holder.querySelector('base[href]'); return b ? b.href : document.baseURI; } });
    for (const [k, sel] of [['forms', 'form'], ['images', 'img'], ['links', 'a[href],area[href]'], ['scripts', 'script'], ['styleSheets', 'none-such']]) own(k, { get: () => listOf(all(sel)) });
    for (const k of ['createElement', 'createElementNS', 'createTextNode', 'createComment', 'createDocumentFragment', 'createAttribute', 'createEvent', 'createRange', 'createTreeWalker', 'createNodeIterator', 'importNode', 'adoptNode']) {
      if (typeof document[k] === 'function') own(k, (...a) => document[k](...a));
    }
    own('querySelectorAll', (sel) => listOf(all(sel)));
    own('querySelector', (sel) => all(sel)[0] || null);
    own('getElementById', (id) => all('#' + CSS.escape(String(id)))[0] || null);
    own('getElementsByTagName', (t) => listOf(String(t) === '*' ? all('*') : all(String(t))));
    own('getElementsByClassName', (c) => listOf(all(String(c).trim().split(/\s+/).map((x) => '.' + CSS.escape(x)).join(''))));
    own('getElementsByName', (n) => listOf(all('[name]').filter((el) => el.getAttribute('name') === String(n))));
    own('contains', (n) => n === doc || holder.contains(n));
    own('hasChildNodes', () => true);
    own('cloneNode', (deep) => detachedDocument(deep ? holder.innerHTML : '', type));
    own('open', () => { doc.body.textContent = ''; doc.head.textContent = ''; return doc; });
    own('write', (...m) => { doc.body.insertAdjacentHTML('beforeend', m.join('')); });
    own('writeln', (...m) => { doc.body.insertAdjacentHTML('beforeend', m.join('') + '\n'); });
    own('close', () => {});
    for (const k of ['append', 'appendChild', 'removeChild', 'insertBefore', 'replaceChild']) own(k, (...a) => (k === 'append' ? doc.body.append(...a) : a[0]));
    for (const k of ['addEventListener', 'removeEventListener', 'dispatchEvent']) own(k, (...a) => holder[k](...a));
    return doc;
  };
  const implementation = {
    hasFeature: () => true,
    createHTMLDocument: (title) => detachedDocument(title === undefined ? '<head></head><body></body>'
      : `<head><title>${String(title).replace(/[&<]/g, (c) => (c === '&' ? '&amp;' : '&lt;'))}</title></head><body></body>`),
    createDocument: (ns, name, doctype) => { const d = new XmlDocument('application/xml'); if (name) d.appendChild(d.createElementNS(ns, name)); return d; },
    createDocumentType: (name) => ({ nodeType: 10, name, publicId: '', systemId: '' }),
  };
  define(D, 'implementation', () => implementation);

  // --- window ----------------------------------------------------------------------------------
  let readyState = 'loading';
  let document = null;
  const WindowPrototype = Object.create(native.isWorker ? EventTarget.prototype : native.windowProperties(EventTarget.prototype));
  Object.setPrototypeOf(G, WindowPrototype);

  // --- text tracks (players check `video.textTracks instanceof TextTrackList`) --------------------
  // Tracks and cues are kept and their events fired; captions are not drawn yet.
  class TextTrackCueList {
    constructor() { illegal(); }
    getCueById(id) { for (const c of this._arr) if (c.id === id) return c; return null; }
  }
  // list[i] for every cue, however many (a caption track has hundreds)
  const isIndex = (k) => typeof k === 'string' && /^(0|[1-9][0-9]*)$/.test(k);
  const cueListOf = (arr) => {
    const l = Object.create(TextTrackCueList.prototype);
    value(l, '_arr', arr);
    Object.defineProperty(l, 'length', { get: () => arr.length });
    l[Symbol.iterator] = function* () { yield* arr; };
    return new Proxy(l, {
      get: (t, k, r) => (isIndex(k) ? arr[+k] : Reflect.get(t, k, r)),
      has: (t, k) => (isIndex(k) ? +k < arr.length : Reflect.has(t, k)),
      ownKeys: (t) => [...arr.keys()].map(String).concat(Reflect.ownKeys(t)),
      getOwnPropertyDescriptor: (t, k) => (isIndex(k) ? (+k < arr.length ? { value: arr[+k], enumerable: true, configurable: true } : undefined)
        : Reflect.getOwnPropertyDescriptor(t, k)),
    });
  };
  class TextTrackCue extends EventTarget {
    constructor(startTime, endTime) { super(); this.id = ''; this.startTime = +startTime || 0; this.endTime = +endTime || 0; this.pauseOnExit = false; this.track = null; }
  }
  class VTTCue extends TextTrackCue {
    constructor(startTime, endTime, text) {
      super(startTime, endTime);
      Object.assign(this, { text: toStr(text), vertical: '', snapToLines: true, line: 'auto', lineAlign: 'start', position: 'auto', positionAlign: 'auto', size: 100, align: 'center', region: null });
    }
    getCueAsHTML() { const f = document.createDocumentFragment(); f.appendChild(document.createTextNode(this.text)); return f; }
  }
  class TextTrack extends EventTarget {
    constructor() { super(); illegal(); }
    get cues() { return this._mode === 'disabled' ? null : cueListOf(this._cues); }
    get activeCues() { return this._mode === 'disabled' ? null : cueListOf([]); }
    get mode() { return this._mode; }
    set mode(v) {
      if (!/^(disabled|hidden|showing)$/.test(v) || v === this._mode) return;
      this._mode = v;
      if (v !== 'disabled') loadTrack(this);
      if (this._list) this._list._fire('change');
    }
    addCue(c) { if (c.track && c.track !== this) c.track.removeCue(c); c.track = this; this._cues.push(c); this._cues.sort((a, b) => a.startTime - b.startTime || b.endTime - a.endTime); }
    removeCue(c) { const i = this._cues.indexOf(c); if (i < 0) throw new DOMException('The cue is not in this track.', 'NotFoundError'); this._cues.splice(i, 1); c.track = null; }
  }
  const makeTextTrack = (kind, label, language, id, mode) => {
    const t = Object.create(TextTrack.prototype);
    Object.defineProperties(t, {
      kind: { value: kind || 'subtitles', enumerable: true }, label: { value: toStr(label), enumerable: true },
      language: { value: toStr(language), enumerable: true }, id: { value: toStr(id), enumerable: true },
      inBandMetadataTrackDispatchType: { value: '' },
      _cues: { value: [] }, _mode: { value: mode || 'disabled', writable: true }, _list: { value: null, writable: true },
      _el: { value: null, writable: true }, _ready: { value: 0, writable: true },
    });
    return t;
  };
  class TextTrackList extends EventTarget {
    constructor() { super(); illegal(); }
    get length() { return this._tracks.length; }
    getTrackById(id) { return this._tracks.find((t) => t.id === id) || null; }
    [Symbol.iterator]() { return this._tracks[Symbol.iterator](); }
    _fire(type, track) {
      const run = () => { const e = new Event(type); if (track) e.track = track; dispatch(this, e); };
      setTimeout(run, 0);
    }
    _add(t) {
      t._list = this;
      const i = this._tracks.length;
      this._tracks.push(t);
      Object.defineProperty(this, i, { get: () => this._tracks[i], configurable: true });
      this._fire('addtrack', t);
    }
  }
  // <track>: one TextTrack per element; its WebVTT file is loaded once the track is not disabled.
  const elementTracks = new WeakMap();
  const trackFor = (el) => {
    let t = elementTracks.get(el);
    if (!t) {
      t = makeTextTrack(el.getAttribute('kind') || 'subtitles', el.getAttribute('label'), el.getAttribute('srclang'), el.id,
                        el.hasAttribute('default') ? 'showing' : 'disabled');
      t._el = el;
      elementTracks.set(el, t);
      if (t._mode !== 'disabled') loadTrack(t);
    }
    return t;
  };
  const vttTime = (s) => {
    const p = s.trim().split(':').map(parseFloat);
    return p.length === 3 ? p[0] * 3600 + p[1] * 60 + p[2] : p[0] * 60 + p[1];
  };
  const parseVtt = (text) => {
    const cues = [];
    for (const block of text.replace(/\r\n?/g, '\n').split(/\n\n+/)) {
      const lines = block.split('\n');
      const at = lines.findIndex((l) => l.includes('-->'));
      if (at < 0) continue;
      const [from, rest] = lines[at].split('-->');
      const c = new VTTCue(vttTime(from), vttTime(rest.trim().split(/\s+/)[0]), lines.slice(at + 1).join('\n'));
      if (at > 0) c.id = lines[at - 1].trim();
      cues.push(c);
    }
    return cues;
  };
  const loadTrack = (t) => {
    const el = t._el;
    if (!el || t._ready !== 0 || !el.src) return;
    t._ready = 1;
    fetch(el.src).then((r) => (r.ok ? r.text() : Promise.reject(new Error('HTTP ' + r.status)))).then((text) => {
      for (const c of parseVtt(text)) t.addCue(c);
      t._ready = 2;
      dispatch(el, new Event('load'));
    }, () => { t._ready = 3; dispatch(el, new Event('error')); });
  };
  const makeTextTrackList = () => {
    const l = Object.create(TextTrackList.prototype);
    Object.defineProperty(l, '_tracks', { value: [] });
    return l;
  };
  const W = (name, v) => {
    value(G, name, v);
    // An interface's objects say what they are: [object Blob].
    const proto = typeof v === 'function' && /^[A-Z]/.test(name) && name === v.name ? v.prototype : null;
    if (proto && !Object.prototype.hasOwnProperty.call(proto, Symbol.toStringTag)) Object.defineProperty(proto, Symbol.toStringTag, { value: name, configurable: true });
  };
  W('window', G); W('self', G); W('frames', G); W('globalThis', G);
  define(G, 'event', () => currentEvent, (v) => value(G, 'event', v));
  define(G, 'parent', () => native.parentWindow());
  define(G, 'top', () => native.topWindow());
  define(G, 'frameElement', () => native.frameElement());
  define(G, 'origin', () => native.origin(), (v) => value(G, 'origin', v));
  define(G, 'length', () => (document ? document.querySelectorAll('iframe,frame').length : 0));
  W('opener', null); W('name', native.frameName()); W('closed', false); W('status', '');
  W('TextTrackList', TextTrackList); W('TextTrack', TextTrack); W('TextTrackCue', TextTrackCue); W('VTTCue', VTTCue);
  W('TextTrackCueList', TextTrackCueList);
  W('Event', Event); W('CustomEvent', CustomEvent); W('MessageEvent', MessageEvent); W('ProgressEvent', ProgressEvent);
  W('ErrorEvent', ErrorEvent); W('UIEvent', UIEvent); W('MouseEvent', MouseEvent); W('KeyboardEvent', KeyboardEvent);
  W('EventTarget', EventTarget);
  // The other standard event interfaces: each copies its init dictionary's members, with these defaults.
  const eventClass = (name, Parent, fields) => {
    const C = { [name]: class extends Parent {
      constructor(t, init) {
        super(...arguments);
        const i = init || {}, s = of(this);
        for (const k in fields) s[k] = i[k] !== undefined ? i[k] : fields[k];
      }
    } }[name];
    eventFields(C, Object.keys(fields));
    W(name, C);
    return C;
  };
  const mods = { ctrlKey: false, shiftKey: false, altKey: false, metaKey: false };
  eventClass('FocusEvent', UIEvent, { relatedTarget: null });
  eventClass('InputEvent', UIEvent, { data: null, inputType: '', isComposing: false, dataTransfer: null });
  eventClass('CompositionEvent', UIEvent, { data: '' });
  eventClass('TouchEvent', UIEvent, { touches: [], targetTouches: [], changedTouches: [], ...mods });
  const PointerEvent = eventClass('PointerEvent', MouseEvent, { pointerId: 0, width: 1, height: 1, pressure: 0, tangentialPressure: 0,
    tiltX: 0, tiltY: 0, twist: 0, pointerType: '', isPrimary: false });
  value(PointerEvent.prototype, 'getCoalescedEvents', function () { return []; });
  value(PointerEvent.prototype, 'getPredictedEvents', function () { return []; });
  const WheelEvent = eventClass('WheelEvent', MouseEvent, { deltaX: 0, deltaY: 0, deltaZ: 0, deltaMode: 0 });
  [['DOM_DELTA_PIXEL', 0], ['DOM_DELTA_LINE', 1], ['DOM_DELTA_PAGE', 2]].forEach(([k, v]) => { Object.defineProperty(WheelEvent, k, { value: v }); Object.defineProperty(WheelEvent.prototype, k, { value: v }); });
  eventClass('DragEvent', MouseEvent, { dataTransfer: null });
  eventClass('AnimationEvent', Event, { animationName: '', elapsedTime: 0, pseudoElement: '' });
  eventClass('TransitionEvent', Event, { propertyName: '', elapsedTime: 0, pseudoElement: '' });
  eventClass('ClipboardEvent', Event, { clipboardData: null });
  eventClass('PopStateEvent', Event, { state: null, hasUAVisualTransition: false });
  eventClass('HashChangeEvent', Event, { oldURL: '', newURL: '' });
  eventClass('PageTransitionEvent', Event, { persisted: false });
  eventClass('StorageEvent', Event, { key: null, oldValue: null, newValue: null, url: '', storageArea: null });
  eventClass('PromiseRejectionEvent', Event, { promise: null, reason: undefined });
  const BeforeUnloadEvent = eventClass('BeforeUnloadEvent', Event, { returnValue: '' });
  define(BeforeUnloadEvent.prototype, 'returnValue', function () { return of(this).returnValue; }, function (v) { of(this).returnValue = toStr(v); });
  eventClass('SubmitEvent', Event, { submitter: null });
  eventClass('FormDataEvent', Event, { formData: null });
  eventClass('ToggleEvent', Event, { oldState: '', newState: '' });
  eventClass('SecurityPolicyViolationEvent', Event, { documentURI: '', referrer: '', blockedURI: '', violatedDirective: '',
    effectiveDirective: '', originalPolicy: '', sourceFile: '', sample: '', disposition: 'enforce', statusCode: 0, lineNumber: 0, columnNumber: 0 });
  W('Window', function Window() { illegal(); });
  G.Window.prototype = WindowPrototype;
  for (const ev of handlerEvents) if (!('on' + ev in G)) value(WindowPrototype, 'on' + ev, null);
  value(WindowPrototype, 'constructor', G.Window);
  Object.defineProperty(WindowPrototype, Symbol.toStringTag, { value: 'Window', configurable: true });
  delete G[Symbol.toStringTag];  // QuickJS's own

  // console
  const fmt = (args) => args.map((a) => {
    if (typeof a === 'string' || typeof a === 'number') return String(a);  // (JSON has no NaN)
    if (a instanceof Error) return a.stack ? `${a}\n${a.stack}` : String(a);
    if (a instanceof Node) return `<${(a.nodeName || '').toLowerCase()}>`;
    try { return JSON.stringify(a) ?? String(a); } catch (e) { return String(a); }
  }).join(' ');
  const counters = {}, timersLog = {};
  W('console', {
    log: (...a) => native.log('log', fmt(a)), info: (...a) => native.log('info', fmt(a)), debug: (...a) => native.log('debug', fmt(a)),
    warn: (...a) => native.log('warn', fmt(a)), error: (...a) => native.log('error', fmt(a)), trace: (...a) => native.log('debug', fmt(a)),
    dir: (...a) => native.log('log', fmt(a)), dirxml: (...a) => native.log('log', fmt(a)), table: (...a) => native.log('log', fmt(a)),
    assert: (c, ...a) => { if (!c) native.log('error', 'Assertion failed: ' + fmt(a)); },
    count: (l = 'default') => native.log('log', `${l}: ${(counters[l] = (counters[l] || 0) + 1)}`), countReset: (l = 'default') => { counters[l] = 0; },
    time: (l = 'default') => { timersLog[l] = native.now(); }, timeEnd: (l = 'default') => native.log('log', `${l}: ${native.now() - (timersLog[l] || 0)}ms`),
    timeLog: (l = 'default') => native.log('log', `${l}: ${native.now() - (timersLog[l] || 0)}ms`),
    group() {}, groupCollapsed() {}, groupEnd() {}, clear() {}, profile() {}, profileEnd() {}, timeStamp() {},
  });

  // timers
  W('setTimeout', (fn, ms, ...args) => native.setTimer(fn, +ms || 0, false, args));
  W('setInterval', (fn, ms, ...args) => native.setTimer(fn, +ms || 0, true, args));
  W('clearTimeout', (id) => native.clearTimer(id));
  W('clearInterval', (id) => native.clearTimer(id));
  // Sixty frames a second (fewer when the page cannot be drawn as often), counted from when the last began, not from when
  // its work was done. All that was asked for since runs together, told the same time.
  let frameAt = 0, frameAsked = new Map(), frameNow = null, frameId = 0, frameTimer = 0;
  const runFrame = () => {
    const now = native.now(), list = frameNow = frameAsked;
    frameTimer = 0; frameAsked = new Map();
    frameAt = Math.max(frameAt + native.frameMs(), now);
    for (const [id, fn] of list) {
      if (!list.delete(id)) continue;  // (cancelled by one before it)
      try { fn(now); } catch (e) { reportError(e); }
    }
    frameNow = null;
  };
  W('requestAnimationFrame', (fn) => {
    if (typeof fn !== 'function') throw new TypeError("Failed to execute 'requestAnimationFrame' on 'Window': parameter 1 is not of type 'Function'.");
    frameAsked.set(++frameId, fn);
    if (!frameTimer) frameTimer = native.setTimer(runFrame, Math.max(0, frameAt - native.now()), false, []);
    return frameId;
  });
  W('cancelAnimationFrame', (id) => { frameAsked.delete(+id); if (frameNow) frameNow.delete(+id); });
  W('requestIdleCallback', (fn) => native.setTimer(() => fn({ didTimeout: false, timeRemaining: () => 50 }), 1, false, []));
  W('cancelIdleCallback', (id) => native.clearTimer(id));
  if (typeof G.queueMicrotask !== 'function') W('queueMicrotask', (fn) => { Promise.resolve().then(fn); });
  // --- structured cloning: structuredClone, every postMessage, history.state, IndexedDB --------------
  // pack() turns a value into what the engine can carry to another document or worker (plain arrays,
  // primitives and buffers), unpack() makes it anew there. A slot is a primitive, or [index into nodes].
  const cloneError = (what) => new DOMException(`${what} could not be cloned.`, 'DataCloneError');
  const classes = new Map([[{}, 'O'], [[], 'A'], [new Date(), 'D'], [/x/, 'R'], [new Map(), 'M'], [new Set(), 'S'], [new Error(), 'E'], [new ArrayBuffer(0), 'B'],
    [new DataView(new ArrayBuffer(0)), 'V'], [Object(0), 'P'], [Object(''), 'P'], [Object(false), 'P'], [Object(0n), 'P'],
    ...[Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, BigInt64Array, BigUint64Array, Float32Array, Float64Array]
      .map((T) => [new T(0), 'V'])].map(([v, kind]) => [native.classId(v), kind]));
  if (typeof Float16Array === 'function') classes.set(native.classId(new Float16Array(0)), 'V');
  if (typeof SharedArrayBuffer === 'function') classes.set(native.classId(new SharedArrayBuffer(0)), 'shared');
  const errorNames = { Error, EvalError, RangeError, ReferenceError, SyntaxError, TypeError, URIError };
  const portIds = new WeakMap();  // MessagePort -> its number in the engine; 0 once it was handed over
  const typedName = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(Uint8Array.prototype), Symbol.toStringTag).get;
  function pack(value, transfer, sender) {
    const list = transfer ? [...(Array.isArray(transfer) || typeof transfer[Symbol.iterator] === 'function' ? transfer : transfer.transfer || [])] : [];
    const ports = [], buffers = [];
    for (const t of list) {
      const id = t !== null && typeof t === 'object' ? portIds.get(t) : undefined;
      if (id !== undefined) {
        if (!id || t === sender || ports.includes(t)) throw cloneError('A MessagePort that is closed, repeated or the sender itself');
        ports.push(t);
      } else if (t !== null && typeof t === 'object' && classes.get(native.classId(t)) === 'B') {
        if (t.detached || buffers.includes(t)) throw cloneError('A detached or repeated ArrayBuffer');
        buffers.push(t);
      } else {
        throw new DOMException('Value not transferable.', 'DataCloneError');
      }
    }
    const nodes = [], seen = new Map();
    const put = (v) => {
      if (v === null || (typeof v !== 'object' && typeof v !== 'function')) {
        if (typeof v === 'symbol') throw cloneError(String(v));
        return v;
      }
      if (seen.has(v)) return [seen.get(v)];
      if (typeof v === 'function') throw cloneError(String(v).slice(0, 80));
      const at = nodes.length, n = [];
      seen.set(v, at);
      nodes.push(n);
      const fields = () => { n.push([], []); for (const k of Object.keys(v)) { const x = put(v[k]); n[n.length - 2].push(k); n[n.length - 1].push(x); } };
      if (portIds.has(v)) {
        if (!ports.includes(v)) throw cloneError('A MessagePort that is not in the transfer list');
        n.push('port', ports.indexOf(v));
      } else if (v instanceof Blob) {
        n.push('blob', v._bytes, v.type);
        if (v instanceof File) n.push(v.name, v.lastModified);
      } else if (v instanceof DOMException) {
        n.push('domexception', v.message, v.name);
      } else if (v instanceof DOMRectReadOnly) {
        n.push('rect', v instanceof DOMRect, v.x, v.y, v.width, v.height);
      } else if (v === G || v instanceof Node || v instanceof Event || v instanceof EventTarget || eventStates.has(v)) {
        throw cloneError(`${Object.prototype.toString.call(v)}`);
      } else switch (classes.get(native.classId(v))) {
        case 'O': n.push('O'); fields(); break;
        case 'A': {
          n.push('A', v.length);
          let plain = true;  // no holes, no names
          const slots = [], keys = Object.keys(v);
          if (keys.length !== v.length || (keys.length && keys[keys.length - 1] !== String(v.length - 1))) plain = false;
          if (plain) { for (let i = 0; i < v.length; i++) slots.push(put(v[i])); n.push(null, slots); } else fields();
          break;
        }
        case 'D': n.push('D', v.getTime()); break;
        case 'R': n.push('R', v.source, v.flags); break;
        case 'M': { const all = [...v]; n.push('M', all.map((e) => put(e[0])), all.map((e) => put(e[1]))); break; }
        case 'S': { const all = [...v]; n.push('S', all.map(put)); break; }
        case 'E': n.push('E', errorNames[v.name] ? String(v.name) : 'Error', Object.prototype.hasOwnProperty.call(v, 'message') ? String(v.message) : null,
          typeof v.stack === 'string' ? v.stack : null, Object.prototype.hasOwnProperty.call(v, 'cause'), put(v.cause)); break;
        case 'B': if (v.detached) throw cloneError('An ArrayBuffer that is detached'); n.push('B', v); break;
        case 'shared': n.push('B', v); break;
        case 'V': { const b = put(v.buffer); n.push('V', typedName.call(v) || 'DataView', b, v.byteOffset, v.length === undefined ? v.byteLength : v.length); break; }
        case 'P': n.push('P', v.valueOf()); break;
        default: throw cloneError(`${Object.prototype.toString.call(v)}`);
      }
      return [at];
    };
    const root = put(value);
    return { packed: [root, nodes, ports.map((p) => portIds.get(p))], ports, buffers };
  }
  // The value is on its way: what was handed over is the sender's no more.
  function handOver({ ports, buffers }) {
    for (const p of ports) { native.portMove(portIds.get(p)); portObjects.delete(portIds.get(p)); portIds.set(p, 0); }
    for (const b of buffers) b.transfer();
  }
  function unpack([root, nodes, portNumbers]) {
    const ports = portNumbers.map((id) => { native.portTake(id); return makePort(id); });
    const made = [];
    const get = (slot) => (Array.isArray(slot) ? make(slot[0]) : slot);
    const fields = (o, keys, slots) => { for (let i = 0; i < keys.length; i++) value_(o, keys[i], get(slots[i])); return o; };
    const value_ = (o, k, v) => { if (k === '__proto__') Object.defineProperty(o, k, { value: v, enumerable: true, configurable: true, writable: true }); else o[k] = v; };
    const make = (at) => {
      if (at in made) return made[at];
      const n = nodes[at];
      const keep = (o) => (made[at] = o);
      switch (n[0]) {
        case 'port': return keep(ports[n[1]]);
        case 'blob': return keep(n.length > 3 ? new File([n[1]], n[3], { type: n[2], lastModified: n[4] }) : new Blob([n[1]], { type: n[2] }));
        case 'domexception': return keep(new DOMException(n[1], n[2]));
        case 'rect': return keep(new (n[1] ? DOMRect : DOMRectReadOnly)(n[2], n[3], n[4], n[5]));
        case 'O': return fields(keep({}), n[1], n[2]);
        case 'A': {
          const a = keep([]);
          if (n[2]) { a.length = n[1]; return fields(a, n[2], n[3]); }
          for (const slot of n[3]) a.push(get(slot));
          return a;
        }
        case 'D': return keep(new Date(n[1]));
        case 'R': return keep(new RegExp(n[1], n[2]));
        case 'M': { const m = keep(new Map()); n[1].forEach((k, i) => m.set(get(k), get(n[2][i]))); return m; }
        case 'S': { const s = keep(new Set()); for (const v of n[1]) s.add(get(v)); return s; }
        case 'E': {
          const e = keep(Object.create(errorNames[n[1]].prototype) && (n[2] === null ? new errorNames[n[1]]() : new errorNames[n[1]](n[2])));
          if (n[3] !== null) value(e, 'stack', n[3]);
          if (n[4]) value(e, 'cause', get(n[5]));
          return e;
        }
        case 'B': return keep(n[1]);
        case 'V': return keep(new G[n[1]](get(n[2]), n[3], n[4]));
        case 'P': return keep(Object(n[1]));
      }
      return undefined;
    };
    return { data: get(root), ports };
  }
  // A copy of it all, with the buffers' bytes.
  const clone = (v, transfer) => {
    if (!transfer && (v === null || (typeof v !== 'object' && typeof v !== 'function' && typeof v !== 'symbol'))) return v;
    const p = pack(v, transfer), copy = native.clone(p.packed);
    handOver(p);
    return unpack(copy).data;
  };
  W('structuredClone', (v, options) => clone(v, options && options.transfer));

  W('atob', (s) => native.atob(toStr(s)));
  W('btoa', (s) => native.btoa(toStr(s)));
  W('reportError', reportError);

  // URL
  const URL_RE = /^([a-z][a-z0-9+.-]*:)(?:\/\/(?:([^:@/]*)(?::([^@/]*))?@)?(\[[^\]]*\]|[^:/?#]*)(?::(\d*))?)?([^?#]*)(\?[^#]*)?(#.*)?$/i;
  const DEFAULT_PORT = { 'http:': '80', 'https:': '443', 'ws:': '80', 'wss:': '443', 'ftp:': '21' };
  // Too few arguments for an interface's constructor, or for a function (arity, below).
  const tooFew = (what, n, got) => new TypeError(`Failed to ${what}: ${n} argument${n > 1 ? 's' : ''} required, but only ${got} present.`);
  const need = (args, n, name) => { if (args.length < n) throw tooFew(`construct '${name}'`, n, args.length); };
  class URLSearchParams {
    constructor(init = '') {
      this._list = [];
      if (init instanceof URLSearchParams) this._list = init._list.map((p) => [...p]);
      else if (Array.isArray(init)) this._list = init.map(([k, v]) => [String(k), String(v)]);
      else if (init && typeof init[Symbol.iterator] === 'function' && typeof init !== 'string') this._list = Array.from(init, ([k, v]) => [String(k), String(v)]);
      else if (init && typeof init === 'object') this._list = Object.keys(init).map((k) => [k, String(init[k])]);
      else this._parse(String(init));
    }
    _parse(s) {
      this._list = [];
      for (const part of s.replace(/^\?/, '').split('&')) {
        if (!part) continue;
        const i = part.indexOf('=');
        const dec = (x) => { try { return decodeURIComponent(x.replace(/\+/g, ' ')); } catch (e) { return x; } };
        this._list.push(i < 0 ? [dec(part), ''] : [dec(part.slice(0, i)), dec(part.slice(i + 1))]);
      }
    }
    _changed() { if (this._url) this._url._setSearch(this.toString()); }
    get size() { return this._list.length; }
    append(k, v) { this._list.push([String(k), String(v)]); this._changed(); }
    delete(k) { this._list = this._list.filter(([n]) => n !== String(k)); this._changed(); }
    get(k) { const p = this._list.find(([n]) => n === String(k)); return p ? p[1] : null; }
    getAll(k) { return this._list.filter(([n]) => n === String(k)).map(([, v]) => v); }
    has(k) { return this._list.some(([n]) => n === String(k)); }
    set(k, v) {
      const i = this._list.findIndex(([n]) => n === String(k));
      if (i < 0) this._list.push([String(k), String(v)]);
      else { this._list[i][1] = String(v); this._list = this._list.filter(([n], j) => j <= i || n !== String(k)); }
      this._changed();
    }
    sort() { this._list.sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0)); this._changed(); }
    forEach(cb, self) { this._list.forEach(([k, v]) => cb.call(self, v, k, this)); }
    keys() { return this._list.map(([k]) => k)[Symbol.iterator](); }
    values() { return this._list.map(([, v]) => v)[Symbol.iterator](); }
    entries() { return this._list.map((p) => [...p])[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    toString() {
      const enc = (x) => encodeURIComponent(x).replace(/%20/g, '+').replace(/[!'()~]/g, (c) => '%' + c.charCodeAt(0).toString(16).toUpperCase());
      return this._list.map(([k, v]) => `${enc(k)}=${enc(v)}`).join('&');
    }
  }
  const blobs = new Map();
  class URL {
    constructor(url, base) {
      const href = native.resolve(toStr(url), base === undefined ? undefined : String(base instanceof URL ? base.href : base));
      if (href === null || (base === undefined && !/^[a-z][a-z0-9+.-]*:/i.test(String(url).trim()))) throw new TypeError(`Invalid URL: ${url}`);
      this._href = href;
      this._params = new URLSearchParams(this.search);
      this._params._url = this;
    }
    static canParse(u, b) { try { new URL(u, b); return true; } catch (e) { return false; } }
    static parse(u, b) { try { return new URL(u, b); } catch (e) { return null; } }
    static createObjectURL(blob) {
      const id = `blob:${location.origin}/${G.crypto.randomUUID()}`;
      blobs.set(id, blob);
      return id;
    }
    static revokeObjectURL(id) { blobs.delete(id); }
    _parts() { return URL_RE.exec(this._href) || []; }
    _rebuild(p) {
      const [, protocol, user, pass, host, port, path, search, hash] = p;
      let auth = '';
      if (host !== undefined) auth = '//' + (user || pass ? `${user || ''}${pass ? ':' + pass : ''}@` : '') + host + (port ? ':' + port : '');
      const href = native.resolve(`${protocol}${auth}${path || ''}${search || ''}${hash || ''}`);
      if (href !== null) this._href = href;
    }
    _setSearch(s) { const p = this._parts(); p[7] = s ? '?' + s : ''; this._rebuild(p); }
    get href() { return this._href; }
    set href(v) { const u = new URL(v); this._href = u._href; this._params._parse(this.search); }
    get protocol() { return this._parts()[1] || ''; }
    set protocol(v) { const p = this._parts(); p[1] = String(v).replace(/:?$/, ':'); this._rebuild(p); }
    get username() { return this._parts()[2] || ''; }
    set username(v) { const p = this._parts(); p[2] = encodeURIComponent(v); this._rebuild(p); }
    get password() { return this._parts()[3] || ''; }
    set password(v) { const p = this._parts(); p[3] = encodeURIComponent(v); this._rebuild(p); }
    get hostname() { return this._parts()[4] || ''; }
    set hostname(v) { const p = this._parts(); p[4] = String(v); this._rebuild(p); }
    get port() { const p = this._parts()[5] || ''; return p === DEFAULT_PORT[this.protocol] ? '' : p; }
    set port(v) { const p = this._parts(); p[5] = String(v); this._rebuild(p); }
    get host() { return this.hostname + (this.port ? ':' + this.port : ''); }
    set host(v) { const [h, po] = String(v).split(':'); const p = this._parts(); p[4] = h; p[5] = po || ''; this._rebuild(p); }
    get origin() {
      const pr = this.protocol;
      if (pr === 'blob:') { try { return new URL(this.pathname).origin; } catch (e) { return 'null'; } }
      return /^(https?|wss?|ftp):$/.test(pr) ? `${pr}//${this.host}` : 'null';
    }
    get pathname() { return this._parts()[6] || ''; }
    set pathname(v) { const p = this._parts(); p[6] = (String(v).startsWith('/') ? '' : '/') + v; this._rebuild(p); }
    get search() { const s = this._parts()[7] || ''; return s === '?' ? '' : s; }
    set search(v) { const s = String(v).replace(/^\?/, ''); const p = this._parts(); p[7] = s ? '?' + s : ''; this._rebuild(p); this._params._parse(s); }
    get searchParams() { return this._params; }
    get hash() { const h = this._parts()[8] || ''; return h === '#' ? '' : h; }
    set hash(v) { const h = String(v).replace(/^#/, ''); const p = this._parts(); p[8] = h ? '#' + h : ''; this._rebuild(p); }
    toString() { return this._href; }
    toJSON() { return this._href; }
  }
  W('URL', URL); W('webkitURL', URL); W('URLSearchParams', URLSearchParams);

  // location and history
  class Location {
    get href() { return native.url(); }
    set href(v) { this.assign(v); }
    assign(v) {
      const target = new URL(toStr(v), native.url());
      const cur = new URL(native.url());
      if (target.href.replace(/#.*$/, '') === cur.href.replace(/#.*$/, '') && target.hash) {
        // A fragment: the URL and history change in this document, which scrolls to the target.
        if (target.href === cur.href) { scrollToFragment(target.hash); return; }
        native.historyPush(target.href, false);
        historyAdd(null);
        scrollToFragment(target.hash);
        native.post(() => dispatch(G, new HashChangeEvent('hashchange', { oldURL: cur.href, newURL: target.href })));
        return;
      }
      native.navigate(target.href);
    }
    replace(v) { this.assign(v); }
    reload() { native.reload(); }
    toString() { return this.href; }
    get ancestorOrigins() { return arrOf([]); }
  }
  for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin']) {
    define(Location.prototype, k, function () { try { return new URL(native.url())[k]; } catch (e) { return ''; } }, function (v) {
      if (k === 'origin') return;
      const u = new URL(native.url()); u[k] = v; this.assign(u.href);
    });
  }
  const location = new Location();
  define(G, 'location', () => location, (v) => { location.href = v; });
  W('Location', Location);
  // The states of this document's history entries (pushState, fragments); the engine keeps their URLs.
  const historyStates = [null];
  let historyAt = 0;
  const historyAdd = (st) => { historyStates.length = ++historyAt; historyStates.push(st); };
  function scrollToFragment(hash) {
    const id = decodeURIComponent(hash.replace(/^#/, ''));
    const el = id ? (document.getElementById(id) || document.querySelector(`a[name="${CSS.escape(id)}"]`)) : null;
    if (el) el.scrollIntoView(); else if (!id || id === 'top') native.scrollTo(0, 0);
  }
  const structured = (s) => (s === undefined ? null : clone(s));
  W('history', {
    get length() { return historyStates.length; },
    get state() { return historyStates[historyAt]; },
    scrollRestoration: 'auto',
    pushState(s, title, url) {
      if (this !== ownHistory && this && this[HISTORY]) return this[HISTORY].push(s, title, url);  // borrowed from another window, for that one's
      const st = structured(s);
      native.historyPush(url == null ? native.url() : toStr(url), false);
      historyAdd(st);
    },
    replaceState(s, title, url) {
      if (this !== ownHistory && this && this[HISTORY]) return this[HISTORY].replace(s, title, url);
      const st = structured(s);
      if (url != null) native.historyPush(toStr(url), true);
      historyStates[historyAt] = st;
    },
    back() { native.historyBack(); },
    go(n) { if (Number(n) < 0) native.historyBack(); else if (Number(n) > 0) native.historyBack(true); else native.reload(); },
    forward() { native.historyBack(true); },
  });
  const ownHistory = G.history, HISTORY = Symbol.for('lwv.history');
  { const { pushState, replaceState } = ownHistory; value(ownHistory, HISTORY, { push: (...a) => pushState.apply(ownHistory, a), replace: (...a) => replaceState.apply(ownHistory, a) }); }

  // lwvHost: messages between the page and the app showing it (the main document only). The page
  // sends strings with lwvHost.postMessage(text) and gets the app's as "message" events (data: text).
  if (native.isTop) {
    const host = new EventTarget();
    host.onmessage = null;
    host.postMessage = (text) => native.hostMessage(toStr(text));
    W('lwvHost', host);
  }

  // navigator, screen
  const ua = native.userAgent;
  const chromeVersion = (/Chrome\/(\d+)/.exec(ua) || [])[1] || '138';
  const navigator = {
    userAgent: ua, appVersion: ua.replace(/^Mozilla\//, ''), appName: 'Netscape', appCodeName: 'Mozilla', product: 'Gecko',
    productSub: '20030107', vendor: 'Google Inc.', vendorSub: '', platform: 'Linux armv8l', language: 'en-US',
    languages: ['en-US', 'en'], onLine: true, cookieEnabled: true, doNotTrack: null, webdriver: false, hardwareConcurrency: 4,
    deviceMemory: Math.min(8, Math.max(0.25, 2 ** Math.round(Math.log2(native.memory(false) / 2 ** 30)))), maxTouchPoints: 0, pdfViewerEnabled: false, plugins: arrOf([]), mimeTypes: arrOf([]),
    userAgentData: {
      brands: [{ brand: 'Chromium', version: chromeVersion }, { brand: 'Google Chrome', version: chromeVersion }, { brand: 'Not)A;Brand', version: '99' }],
      mobile: /Mobile/.test(ua), platform: /Android/.test(ua) ? 'Android' : 'Linux',
      getHighEntropyValues: () => Promise.resolve({}), toJSON() { return { brands: this.brands, mobile: this.mobile, platform: this.platform }; },
    },
    connection: { effectiveType: '4g', downlink: 10, rtt: 50, saveData: false, addEventListener() {}, removeEventListener() {} },
    javaEnabled: () => false,
    sendBeacon: (url, data) => { try { native.request('POST', url, [], data === undefined ? null : data, 'other', () => {}); return true; } catch (e) { return false; } },
    vibrate: () => false,
    clipboard: { writeText: () => Promise.resolve(), readText: () => Promise.resolve('') },
    permissions: { query: () => Promise.resolve({ state: 'prompt', onchange: null }) },
    mediaDevices: { enumerateDevices: () => Promise.resolve([]), getUserMedia: () => Promise.reject(new Error('NotAllowedError')) },
    storage: { estimate: () => Promise.resolve({ quota: 1e9, usage: 0 }), persist: () => Promise.resolve(false) },
    getBattery: () => Promise.resolve({ charging: true, level: 1, chargingTime: 0, dischargingTime: Infinity, addEventListener() {} }),
    registerProtocolHandler() {},
    // no key systems (DRM): as a browser without the one asked for
    requestMediaKeySystemAccess: () => Promise.reject(new DOMException('Unsupported keySystem or supportedConfigurations.', 'NotSupportedError')),
  };
  W('navigator', navigator);
  // EME's interfaces, which players' polyfills and checks expect to find; with no key system, none is made
  // (their methods are looked for as well: Vimeo's player takes a browser without them for one it cannot run in).
  class MediaKeySystemAccess {
    constructor() { illegal(); }
    get keySystem() { return illegal(); }
    getConfiguration() { return illegal(); }
    createMediaKeys() { return illegal(); }
  }
  class MediaKeys {
    constructor() { illegal(); }
    createSession() { return illegal(); }
    setServerCertificate() { return illegal(); }
    getStatusForPolicy() { return illegal(); }
  }
  class MediaKeySession extends EventTarget {
    constructor() { super(); illegal(); }
    generateRequest() { return illegal(); }
    load() { return illegal(); }
    update() { return illegal(); }
    close() { return illegal(); }
    remove() { return illegal(); }
  }
  class MediaKeyStatusMap {
    constructor() { illegal(); }
    get size() { return illegal(); }
    get() { return illegal(); }
    has() { return illegal(); }
  }
  class MediaKeyMessageEvent extends Event {
    constructor(type, init = {}) { super(type, init); Object.assign(of(this), { messageType: init.messageType || 'license-request', message: init.message || new ArrayBuffer(0) }); }
  }
  eventFields(MediaKeyMessageEvent, ['messageType', 'message']);
  class MediaEncryptedEvent extends Event {
    constructor(type, init = {}) { super(type, init); Object.assign(of(this), { initDataType: init.initDataType || '', initData: init.initData || null }); }
  }
  eventFields(MediaEncryptedEvent, ['initDataType', 'initData']);
  W('MediaKeySystemAccess', MediaKeySystemAccess); W('MediaKeys', MediaKeys); W('MediaKeySession', MediaKeySession);
  W('MediaKeyStatusMap', MediaKeyStatusMap); W('MediaKeyMessageEvent', MediaKeyMessageEvent); W('MediaEncryptedEvent', MediaEncryptedEvent);
  W('clientInformation', navigator);
  W('screen', { width: 1920, height: 1080, availWidth: 1920, availHeight: 1080, availLeft: 0, availTop: 0, colorDepth: 24, pixelDepth: 24,
    orientation: { type: 'landscape-primary', angle: 0, addEventListener() {}, lock: () => Promise.resolve() } });
  // the viewport's size: the app may change it (hooks.resize)
  let vw = native.viewportWidth, vh = native.viewportHeight;
  for (const k of ['innerWidth', 'outerWidth']) define(G, k, () => vw);
  for (const k of ['innerHeight', 'outerHeight']) define(G, k, () => vh);
  let screenWidth = native.screenWidth;
  define(G, 'devicePixelRatio', () => 1920 / screenWidth);
  for (const k of ['screenX', 'screenY', 'screenLeft', 'screenTop']) W(k, 0);
  for (const k of ['scrollX', 'pageXOffset']) define(G, k, () => native.scrollPosition()[0]);
  for (const k of ['scrollY', 'pageYOffset']) define(G, k, () => native.scrollPosition()[1]);
  class VisualViewport extends EventTarget {
    constructor() { super(); illegal(); }
    get width() { return vw; } get height() { return vh; } get scale() { return 1; }
    get offsetLeft() { return 0; } get offsetTop() { return 0; }
    get pageLeft() { return native.scrollPosition()[0]; } get pageTop() { return native.scrollPosition()[1]; }
  }
  handlerFields(VisualViewport, ['onresize', 'onscroll', 'onscrollend']);
  W('VisualViewport', VisualViewport); W('visualViewport', Object.create(VisualViewport.prototype));
  const scrollArgs = (a, b) => (a && typeof a === 'object' ? [a.left, a.top] : [a, b]);
  W('scrollTo', (a, b) => { const [x, y] = scrollArgs(a, b); const [cx, cy] = native.scrollPosition(); native.scrollTo(x === undefined ? cx : +x || 0, y === undefined ? cy : +y || 0); });
  W('scroll', G.scrollTo);
  W('scrollBy', (a, b) => { const [x, y] = scrollArgs(a, b); const [cx, cy] = native.scrollPosition(); native.scrollTo(cx + (+x || 0), cy + (+y || 0)); });
  for (const m of ['focus', 'blur', 'moveTo', 'resizeTo', 'print', 'stop']) W(m, () => {});
  W('alert', (m) => native.log('info', `alert: ${toStr(m)}`));
  W('confirm', (m) => { native.log('info', `confirm: ${toStr(m)}`); return true; });
  W('prompt', (m, d) => { native.log('info', `prompt: ${toStr(m)}`); return d === undefined ? '' : String(d); });
  W('open', (url, name) => {
    const where = targetOf(name === undefined ? '' : name);
    if (url && where instanceof Element) { native.navigate(String(url), 'GET', '', '', where); return where.contentWindow; }
    if (url && (/^_(top|parent)$/.test(where) || /^\s*_self\s*$/i.test(toStr(name)))) { native.navigate(String(url), 'GET', '', '', where); return G; }
    if (url) native.media(String(url), 'other');
    return null;
  });
  W('close', () => {});
  W('getSelection', () => theSelection);
  // What the renderer makes of its styles, each time it is asked (the object follows the element). Without
  // a renderer: the element's own style attribute.
  const readOnlyStyle = () => { throw new DOMException("Failed to modify the 'CSSStyleDeclaration': These styles are computed, and therefore read-only.", 'NoModificationAllowedError'); };
  W('getComputedStyle', (el, part) => {
    if (!(el instanceof Element)) throw new TypeError("Failed to execute 'getComputedStyle' on 'Window': parameter 1 is not of type 'Element'.");
    const m = part ? /^::?(before|after)$/i.exec(toStr(part)) : null, pseudo = m ? (m[1].toLowerCase() === 'before' ? 1 : 2) : 0;
    const own = pseudo ? {} : styleProxy(el);
    if (!native.drawn) {
      return new Proxy(own, { get(t, k) {
        const v = t[k];
        if (k === 'display' && !v) return /^(span|a|b|i|em|strong|img|video|iframe)$/.test(el.localName) ? 'inline' : 'block';
        if (k === 'visibility' && !v) return 'visible';
        return v;
      } });
    }
    const all = () => { const list = native.computedStyle(el, null, pseudo) || [], m = new Map(); for (let i = 0; i < list.length; i += 2) m.set(list[i], list[i + 1]); return m; };
    const read = (name) => {
      const v = native.computedStyle(el, name, pseudo);
      if (name.startsWith('--')) return v || '';
      if (v === null) return '';
      if (name === 'z-index' && own.zIndex) return own.zIndex;
      if (name === 'text-align' && own.textAlign === 'left') return 'left';
      if ((name === 'left' || name === 'top') && !pseudo && !v.endsWith('px') && read('position') === 'absolute') return `${(name === 'left' ? el.offsetLeft : el.offsetTop) - (parseFloat(read('margin-' + name)) || 0)}px`;
      if (v !== undefined) return v;
      return pseudo ? '' : own.getPropertyValue(name);
    };
    const functions = { getPropertyValue(p) { return read(/^--/.test(p) ? String(p) : cssName(toStr(p))); }, getPropertyPriority: () => '', item(i) { return [...all().keys()][i] || ''; },
      setProperty: readOnlyStyle, removeProperty: readOnlyStyle };
    return new Proxy(Object.create(CSSStyleDeclaration.prototype), {
      get(t, k) {
        if (typeof k !== 'string') return t[k];
        if (functions[k]) return functions[k];
        if (k === 'length') return all().size;
        if (k === 'cssText') return '';
        if (/^\d+$/.test(k)) return [...all().keys()][k];
        if (k in t && k !== 'cssFloat') return t[k];
        return read(k === 'cssFloat' ? 'float' : cssName(k));
      },
      set: readOnlyStyle,
      has: (t, k) => k in t || (typeof k === 'string' && (k === 'cssText' || k === 'length' || Object.hasOwn(functions, k) || /^\d+$/.test(k) ? !/^\d/.test(k) || k < all().size : knowsStyle(k))),
    });
  });
  // Media queries, for what this is: a screen, seen from the sofa, with a pointer (and a remote).
  const mediaLength = (v) => { const m = /^([+-]?[\d.]+)(px|em|rem|cm|mm|in|pt|pc)?$/.exec(v); return m && (m[2] || +m[1] === 0) ? +m[1] * { px: 1, em: 16, rem: 16, cm: 96 / 2.54, mm: 96 / 25.4, in: 96, pt: 96 / 72, pc: 16 }[m[2] || 'px'] : NaN; };
  const mediaRatio = (v) => { const m = /^([\d.]+)(?:\s*\/\s*([\d.]+))?$/.exec(v); return m ? m[1] / (m[2] || 1) : NaN; };
  const mediaResolution = (v) => { const m = /^([\d.]+)(dppx|x|dpi|dpcm)$/.exec(v); return m ? m[1] / { dppx: 1, x: 1, dpi: 96, dpcm: 96 / 2.54 }[m[2]] : NaN; };
  const mediaRanges = {
    width: [() => vw, mediaLength], height: [() => vh, mediaLength], 'device-width': [() => G.screen.width, mediaLength], 'device-height': [() => G.screen.height, mediaLength],
    'aspect-ratio': [() => vw / vh, mediaRatio], 'device-aspect-ratio': [() => G.screen.width / G.screen.height, mediaRatio],
    resolution: [() => G.devicePixelRatio, mediaResolution], '-webkit-device-pixel-ratio': [() => G.devicePixelRatio, parseFloat],
    color: [() => 8, parseFloat], 'color-index': [() => 0, parseFloat], monochrome: [() => 0, parseFloat],
  };
  const mediaWords = {
    orientation: () => (vw >= vh ? ['landscape'] : ['portrait']), hover: () => ['hover'], 'any-hover': () => ['hover'], pointer: () => ['fine'], 'any-pointer': () => ['fine'],
    'prefers-color-scheme': () => ['light'], 'prefers-reduced-motion': () => ['no-preference'], 'prefers-reduced-transparency': () => ['no-preference'],
    'prefers-reduced-data': () => ['no-preference'], 'prefers-contrast': () => ['no-preference'], 'forced-colors': () => ['none'], 'inverted-colors': () => ['none'],
    'color-gamut': () => ['srgb'], 'dynamic-range': () => ['standard'], 'video-dynamic-range': () => ['standard'], 'display-mode': () => ['browser'], scripting: () => ['enabled'],
    update: () => ['fast'], 'overflow-block': () => ['scroll'], 'overflow-inline': () => ['scroll'], grid: () => ['0'], scan: () => [],
  };
  const compare = (a, op, b) => (op === '<' ? a < b : op === '<=' ? a <= b : op === '>' ? a > b : op === '>=' ? a >= b : Math.abs(a - b) < 1e-4);
  const FLIP = { '<': '>', '<=': '>=', '>': '<', '>=': '<=', '=': '=' };
  // (feature): true, false, or null for one that is not known.
  const mediaFeature = (text) => {
    const t = text.trim().toLowerCase();
    let m = /^([a-z-]+)$/.exec(t);
    if (m) return mediaRanges[m[1]] ? mediaRanges[m[1]][0]() !== 0 : mediaWords[m[1]] ? mediaWords[m[1]]().some((w) => w !== 'none' && w !== 'no-preference' && w !== '0') : null;
    m = /^([a-z-]+)\s*:\s*(.+)$/.exec(t);
    if (m) {
      const bound = /^(-webkit-)?(min|max)-(.+)$/.exec(m[1]), name = bound ? (bound[1] || '') + bound[3] : m[1];
      if (mediaRanges[name]) { const v = mediaRanges[name][1](m[2]); return isNaN(v) ? null : compare(mediaRanges[name][0](), bound ? (bound[2] === 'min' ? '>=' : '<=') : '=', v); }
      return mediaWords[name] && !bound ? mediaWords[name]().includes(m[2]) : null;
    }
    m = /^(.+?)\s*(<=|>=|<|>|=)\s*(.+?)(?:\s*(<=|>=|<|>)\s*(.+))?$/.exec(t);
    if (!m) return null;
    const left = mediaRanges[m[1]], range = left || mediaRanges[m[3]];
    if (!range || (left && m[4])) return null;
    const one = range[1](left ? m[3] : m[1]), two = m[4] ? range[1](m[5]) : 0;
    if (isNaN(one) || isNaN(two)) return null;
    return compare(range[0](), left ? m[2] : FLIP[m[2]], one) && (!m[4] || compare(range[0](), m[4], two));
  };
  // and / or / not over parenthesised parts, each a feature or a condition; leaf: what decides one.
  const condition = (text, leaf) => {
    const parts = [], words = [];
    let depth = 0, start = 0, word = '';
    for (let i = 0; i < text.length; i++) {
      const c = text[i];
      if (c === '(') { if (depth++ === 0) { words.push(word.trim().toLowerCase()); word = ''; start = i + 1; } } else if (c === ')') { if (--depth < 0) return null; if (depth === 0) parts.push(text.slice(start, i)); } else if (depth === 0) word += c;
    }
    if (depth !== 0 || word.trim() || !parts.length) return null;
    const value_ = (i, fn) => { const t = parts[i].trim(); return fn ? leaf(t, fn) : /^(\(|not\b|[a-z-]+\()/i.test(t) ? condition(t, leaf) : leaf(t, ''); };
    const word_ = (i) => { const m = /^((?:and|or|not)\b)?\s*(not\b)?\s*([a-z-]*)$/.exec(words[i]); return m; };
    let out = null, joined = '';
    for (let i = 0; i < parts.length; i++) {
      const m = word_(i);
      if (!m) return null;
      const join = i === 0 ? (m[1] === 'not' ? 'not' : m[1] ? null : '') : m[1];
      if (join === null || (i > 0 && (!join || join === 'not' || (joined && joined !== join)))) return null;
      const v = value_(i, m[3]);
      if (v === null) return null;
      const here = (join === 'not') !== !!m[2] ? !v : v;
      out = i === 0 ? here : join === 'and' ? out && here : out || here;
      if (i > 0) joined = join;
    }
    return out;
  };
  const mediaQuery = (text) => {
    const m = /^\s*(?:(not|only)\s+)?([a-z-]+)(?:\s+and\s+(.*))?$/is.exec(text);
    if (m && !/^(not|only|and|or)$/i.test(m[2])) {
      const rest = m[3] ? condition(m[3], mediaFeature) : true;
      return rest === null ? false : (/^(all|screen)$/i.test(m[2]) && rest) !== /^not$/i.test(m[1] || '');
    }
    return condition(text, mediaFeature) === true;
  };
  const mediaMatches = (list) => !list.trim() || list.split(/,(?![^(]*\))/).some(mediaQuery);
  const mediaLists = new Set();  // those someone listens to
  const mediaState = new WeakMap();
  class MediaQueryList extends EventTarget {
    constructor() { super(); illegal(); }
    get media() { return mediaState.get(this).media; }
    get matches() { return mediaMatches(this.media); }
    addEventListener(type, ...rest) { super.addEventListener(type, ...rest); mediaLists.add(this); }
    addListener(cb) { if (cb) this.addEventListener('change', cb); }
    removeListener(cb) { this.removeEventListener('change', cb); }
  }
  handlerFields(MediaQueryList, ['onchange'], (list) => mediaLists.add(list));
  const MediaQueryListEvent = eventClass('MediaQueryListEvent', Event, { matches: false, media: '' });
  W('MediaQueryList', MediaQueryList);
  W('matchMedia', (q) => {
    const list = Object.create(MediaQueryList.prototype), media = toStr(q).trim().replace(/\s+/g, ' ').replace(/\s*:\s*/g, ': ').replace(/\s*\/\s*/g, ' / ').toLowerCase();
    mediaState.set(list, { media, was: mediaMatches(media) });
    return list;
  });
  const mediaChanged = () => {
    for (const list of mediaLists) {
      const state = mediaState.get(list), matches = list.matches;
      if (matches === state.was) continue;
      state.was = matches;
      dispatch(list, new MediaQueryListEvent('change', { matches, media: state.media }));
    }
  };
  W('chrome', { app: { isInstalled: false }, runtime: {}, csi: () => ({}), loadTimes: () => ({}) });

  // postMessage: delivered as a task in the window it was called on, from this one (the function is the
  // caller's, also through a view of another window).
  const postTo = (id, data, targetOrigin, transfer) => {
    const options = targetOrigin !== null && typeof targetOrigin === 'object' ? targetOrigin : { targetOrigin, transfer };
    let wanted = options.targetOrigin === undefined ? '/' : toStr(options.targetOrigin);
    if (wanted === '/') wanted = native.origin();
    else if (wanted !== '*') {
      try { wanted = new URL(wanted).origin; } catch (e) { throw new DOMException(`Failed to execute 'postMessage' on 'Window': Invalid target origin '${wanted}' in a call to 'postMessage'.`, 'SyntaxError'); }
    }
    const p = pack(data, options.transfer);
    native.windowPost(id, p.packed, wanted);
    handOver(p);
  };
  W('postMessage', function (data, targetOrigin, transfer) { postTo(native.frameId, data, targetOrigin, transfer); });

  // Another frame's window, as this frame's scripts hold it: whatever document the frame shows now. Of
  // another origin, only what browsers allow there: messages, its frames, and where it goes.
  const windowStates = new Map();
  const crossOriginNames = ['postMessage', 'closed', 'frames', 'length', 'location', 'parent', 'self', 'top', 'window', 'opener', 'focus', 'blur', 'close'];
  const windowProxy = (id) => {
    const state = { last: null, gone: false, own: new Map() };
    windowStates.set(id, state);
    const now = () => (state.gone ? state.last : native.windowAt(id));
    const open = () => state.gone || native.windowSameOrigin(id);
    const refuse = (what) => {
      throw new DOMException(`${what} 'Window': Blocked a frame with origin "${native.origin()}" from accessing a cross-origin frame.`, 'SecurityError');
    };
    const named = (k) => `Failed to read a named property '${String(k)}' from`;
    const go = (v) => { const w = now(); if (w) w.location.href = new URL(toStr(v), document.baseURI).href; };
    // Functions and the location of a window of another origin: this frame's own objects, so that nothing
    // of that window is reached through them.
    const kept = (k, make) => { let v = state.own.get(k); if (!v) state.own.set(k, (v = make())); return v; };
    const postMessage = () => kept('postMessage', () => ({ postMessage(message) { need1(arguments); postTo(id, ...arguments); } }).postMessage);
    const need1 = (a) => { if (!a.length) throw tooFew("execute 'postMessage' on 'Window'", 1, 0); };
    const crossOrigin = (k) => {
      const w = now();
      if (k === 'window' || k === 'self' || k === 'frames') return view;
      if (k === 'closed') return !w;
      if (k === 'length') return w ? w.length : 0;
      if (k === 'parent' || k === 'top' || k === 'opener') return w ? native.windowView(w[k]) : null;
      if (k === 'postMessage') return postMessage();
      if (k === 'focus' || k === 'blur' || k === 'close') return kept(k, () => function () {});
      if (k === 'location') {
        return kept(k, () => new Proxy({}, {
          get: (t, p) => { if (p === 'replace') return go; if (p === 'then' || typeof p === 'symbol') return undefined; return refuse(`Failed to read a named property '${String(p)}' from 'Location' on`); },
          set: (t, p, v) => { if (p !== 'href') refuse(`Failed to set a named property '${String(p)}' on`); go(v); return true; },
          has: () => refuse('Failed to read'), ownKeys: () => ['href', 'replace'],
          getOwnPropertyDescriptor: () => refuse('Failed to read'), defineProperty: () => refuse('Failed to set'), deleteProperty: () => refuse('Failed to delete'),
        }));
      }
      if (typeof k === 'string' && /^\d+$/.test(k) && w && k < w.length) return native.windowView(w[k]);
      if (k === 'then' || k === Symbol.toStringTag || k === Symbol.hasInstance || k === Symbol.isConcatSpreadable) return undefined;
      return refuse(named(k));
    };
    const view = new Proxy({}, {
      get(t, k) {
        if (!open()) return crossOrigin(k);
        const w = now();
        if (state.gone) { if (k === 'closed') return true; if (k === 'parent' || k === 'top' || k === 'frameElement') return null; }
        if (!w) return undefined;
        if (k === 'postMessage') return postMessage();
        const v = w[k];
        return v !== null && typeof v === 'object' ? native.windowView(v) : v;
      },
      set(t, k, v) {
        if (k === 'location') { go(v); return true; }
        if (!open()) refuse(`Failed to set a named property '${String(k)}' on`);
        const w = now();
        if (w) w[k] = v;
        return true;
      },
      has(t, k) {
        if (!open()) { if (crossOriginNames.includes(k)) return true; crossOrigin(k); return false; }
        const w = now();
        return !!w && k in w;
      },
      deleteProperty(t, k) { if (!open()) refuse(`Failed to delete a named property '${String(k)}' from`); const w = now(); return !w || Reflect.deleteProperty(w, k); },
      ownKeys() { if (!open()) return [...crossOriginNames, 'then']; const w = now(); return w ? Reflect.ownKeys(w) : []; },
      getOwnPropertyDescriptor(t, k) {
        if (!open()) return { value: crossOrigin(k), configurable: true, enumerable: false, writable: false };
        const w = now(), d = w ? Reflect.getOwnPropertyDescriptor(w, k) : undefined;
        if (d) { d.configurable = true; if (d.value !== null && typeof d.value === 'object') d.value = native.windowView(d.value); }
        return d;
      },
      defineProperty(t, k, d) { if (!open()) refuse(`Failed to set a named property '${String(k)}' on`); const w = now(); return !!w && Reflect.defineProperty(w, k, d); },
      getPrototypeOf() { const w = open() ? now() : null; return w ? Reflect.getPrototypeOf(w) : null; },
      setPrototypeOf(t, p) { return p === this.getPrototypeOf(); },
      preventExtensions() { return false; },
    });
    return view;
  };

  // storage
  // Kept by the engine per origin (localStorage also between runs), shared by the origin's documents.
  class Storage {
    constructor(local) { value(this, '_l', !!local); }
    get length() { return native.storage(4, this._l).length; }
    key(i) { return native.storage(4, this._l)[i] ?? null; }
    getItem(k) { return native.storage(0, this._l, toStr(k)); }
    setItem(k, v) {
      if (!native.storage(1, this._l, toStr(k), toStr(v))) throw new DOMException('The quota has been exceeded.', 'QuotaExceededError');
    }
    removeItem(k) { native.storage(2, this._l, toStr(k)); }
    clear() { native.storage(3, this._l); }
  }
  const storage = (local) => new Proxy(new Storage(local), {
    get: (t, k) => (typeof k === 'string' && !(k in t) ? (t.getItem(k) ?? undefined) : (typeof t[k] === 'function' ? t[k].bind(t) : t[k])),
    set: (t, k, v) => { t.setItem(k, v); return true; },
    deleteProperty: (t, k) => { t.removeItem(k); return true; },
    has: (t, k) => (k in t) || (typeof k === 'string' && t.getItem(k) !== null),
    ownKeys: (t) => native.storage(4, t._l),
    getOwnPropertyDescriptor: (t, k) => {
      const v = typeof k === 'string' ? t.getItem(k) : null;
      return v !== null ? { value: v, enumerable: true, configurable: true, writable: true } : undefined;
    },
  });
  W('Storage', Storage);
  W('localStorage', native.domStorage ? storage(true) : null);
  W('sessionStorage', native.domStorage ? storage(false) : null);

  // encoding
  class TextEncoder {
    get encoding() { return 'utf-8'; }
    encode(s = '') { return new Uint8Array(native.utf8Encode(String(s))); }
    encodeInto(s, dest) { const b = this.encode(s); const n = Math.min(b.length, dest.length); dest.set(b.subarray(0, n)); return { read: s.length, written: n }; }
  }
  class TextDecoder {
    constructor(label = 'utf-8', options = {}) {
      this._enc = String(label).trim().toLowerCase();
      if (/^(utf-?8|unicode-1-1-utf-8)$/.test(this._enc)) this._enc = 'utf-8';
      this._fatal = !!(options && options.fatal); this._ignoreBOM = !!(options && options.ignoreBOM);
      this._pending = null; this._started = false;
    }
    get encoding() { return this._enc; }
    get fatal() { return this._fatal; }
    get ignoreBOM() { return this._ignoreBOM; }
    // { stream: true } keeps a sequence cut at the chunk's end for the next call
    decode(buf, options) {
      const stream = !!(options && options.stream);
      let bytes = buf === undefined || buf === null ? new Uint8Array(0)
        : buf instanceof ArrayBuffer ? new Uint8Array(buf) : new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
      if (this._enc !== 'utf-8') {
        let s = '';
        for (let i = 0; i < bytes.length; i++) s += String.fromCharCode(bytes[i]);
        return s;
      }
      if (this._pending) { const b = new Uint8Array(this._pending.length + bytes.length); b.set(this._pending); b.set(bytes, this._pending.length); bytes = b; }
      let end = bytes.length;
      if (stream) {
        let i = end - 1, back = 0;
        while (i >= 0 && back < 3 && (bytes[i] & 0xc0) === 0x80) { i--; back++; }
        if (i >= 0) { const b = bytes[i]; const need = b >= 0xf0 ? 4 : b >= 0xe0 ? 3 : b >= 0xc0 ? 2 : 1; if (need > end - i) end = i; }
      }
      this._pending = stream && end < bytes.length ? bytes.slice(end) : null;
      const part = bytes.subarray(0, end);
      let s = end ? native.utf8Decode(part) : '';
      if (this._fatal && s.indexOf('\ufffd') >= 0) {
        let literal = false;
        for (let i = 0; i + 2 < part.length && !literal; i++) literal = part[i] === 0xef && part[i + 1] === 0xbf && part[i + 2] === 0xbd;
        if (!literal) { this._pending = null; this._started = false; throw new TypeError('The encoded data was not valid utf-8'); }
      }
      if (!this._started && !this._ignoreBOM && s.charCodeAt(0) === 0xfeff) s = s.slice(1);
      if (end) this._started = true;
      if (!stream) this._started = false;
      return s;
    }
  }
  W('TextEncoder', TextEncoder); W('TextDecoder', TextDecoder);
  // --- WebAssembly (wasm.cpp runs it) ----------------------------------------------------------------
  {
    const wasm = native.wasm;
    const subError = (name) => {
      const C = class extends Error { constructor(...a) { super(...a); } };
      Object.defineProperty(C, 'name', { value: name });
      value(C.prototype, 'name', name);
      return C;
    };
    const CompileError = subError('CompileError'), LinkError = subError('LinkError'), RuntimeError = subError('RuntimeError');
    const arrayFrom = Array.from;
    wasm.setup([CompileError, LinkError, RuntimeError, (v) => {
      if (v === null || typeof v !== 'object' || typeof v[Symbol.iterator] !== 'function') throw new TypeError('the imported function must return an iterable');
      return arrayFrom(v);
    }]);
    const ID = new WeakMap();  // wrapper -> its number
    const ids = (o, C) => { if (!(o instanceof C) || !ID.has(o)) throw new TypeError('Receiver is not a WebAssembly.' + C.name); return ID.get(o); };
    const made = { memory: new Map(), table: new Map(), global: new Map() };  // number -> wrapper
    const wrap = (kind, C, n) => {
      let o = made[kind].get(n);
      if (!o) { o = Object.create(C.prototype); ID.set(o, n); made[kind].set(n, o); }
      return o;
    };
    const make = (kind, self, n) => { ID.set(self, n); made[kind].set(n, self); };
    const u32 = (v, what) => {
      const n = Math.trunc(Number(v));
      if (!(n >= 0 && n <= 4294967295)) throw new TypeError('WebAssembly: ' + what + ' must be an unsigned 32-bit number');
      return n;
    };
    const limits = (d, what, most) => {
      if (d === null || typeof d !== 'object' && typeof d !== 'function') throw new TypeError('WebAssembly.' + what + ': a descriptor is needed');
      const min = d.initial !== undefined ? d.initial : d.minimum;
      if (min === undefined) throw new TypeError('WebAssembly.' + what + ": property 'initial' is required");
      const a = u32(min, 'initial'), b = d.maximum === undefined ? undefined : u32(d.maximum, 'maximum');
      if (a > most || (b !== undefined && b > most)) throw new TypeError('WebAssembly.' + what + ': too big');
      if (b !== undefined && b < a) throw new RangeError('WebAssembly.' + what + ': maximum is below initial');
      return [a, b];
    };
    const VALUE_TYPES = ['i32', 'i64', 'f32', 'f64', 'funcref', 'anyfunc', 'externref'];
    const bytesIn = (b) => {
      if (b instanceof ArrayBuffer) return new Uint8Array(b);
      if (ArrayBuffer.isView(b)) return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
      throw new TypeError('WebAssembly: the first argument must be an ArrayBuffer or a typed array');
    };
    class Module {
      constructor(bytes) { ID.set(this, wasm.compile(bytesIn(bytes))); }
      static imports(m) { return wasm.info(ids(m, Module))[0].map(([module, name, kind]) => ({ module, name, kind })); }
      static exports(m) { return wasm.info(ids(m, Module))[1].map(([name, kind]) => ({ name, kind })); }
      static customSections(m, name) {
        if (name === undefined) throw new TypeError('WebAssembly.Module.customSections: a name is needed');
        return wasm.custom(ids(m, Module), String(name));
      }
    }
    class Memory {
      constructor(d) { make('memory', this, wasm.memNew(...limits(d, 'Memory', 65536))); }
      get buffer() { return wasm.memBuffer(ids(this, Memory)); }
      grow(n) { return wasm.memGrow(ids(this, Memory), u32(n, 'delta')); }
    }
    class Table {
      constructor(d, init) {
        const l = limits(d, 'Table', 4294967295), t = String(d.element);
        if (t !== 'anyfunc' && t !== 'funcref' && t !== 'externref') throw new TypeError("WebAssembly.Table: 'element' must be a reference type");
        // an externref table starts with undefined, a funcref one with null
        make('table', this, wasm.tableNew(t, l[0], l[1], arguments.length > 1 && init !== undefined ? init : t === 'externref' && arguments.length > 1 ? init : undefined));
      }
      get length() { return wasm.tableLength(ids(this, Table)); }
      get(i) { return wasm.tableGet(ids(this, Table), u32(i, 'index')); }
      set(i, v) { const t = ids(this, Table); i = u32(i, 'index'); if (arguments.length > 1) wasm.tableSet(t, i, v); else wasm.tableSet(t, i); }
      grow(n, v) { const t = ids(this, Table); n = u32(n, 'delta'); return arguments.length > 1 ? wasm.tableGrow(t, n, v) : wasm.tableGrow(t, n); }
    }
    class Global {
      constructor(d, v) {
        if (d === null || typeof d !== 'object') throw new TypeError('WebAssembly.Global: a descriptor is needed');
        const t = String(d.value);
        if (!VALUE_TYPES.includes(t)) throw new TypeError("WebAssembly.Global: 'value' must be a value type");
        if (v === undefined && !(t === 'externref' && arguments.length > 1)) v = t === 'i64' ? 0n : t[0] === 'i' || t[0] === 'f' && t !== 'funcref' ? 0 : t === 'externref' ? undefined : null;
        make('global', this, wasm.globalNew(t, !!d.mutable, v));
      }
      get value() { return wasm.globalGet(ids(this, Global)); }
      set value(v) { wasm.globalSet(ids(this, Global), v); }
      valueOf() { return this.value; }
    }
    const resolveImports = (m, imports) => {
      const wanted = wasm.info(m)[0];
      if (wanted.length && (imports === undefined || imports === null || typeof imports !== 'object' && typeof imports !== 'function')) {
        throw new TypeError('WebAssembly.Instance: imports must be an object');
      }
      return wanted.map(([module, name, kind, type, mutable], i) => {
        const from = imports[module], where = 'WebAssembly.Instance: import ' + module + '.' + name + ': ';
        if (from === null || typeof from !== 'object' && typeof from !== 'function') throw new TypeError(where + 'module is not an object or function');
        const v = from[name];
        if (kind === 'function') {
          if (typeof v !== 'function') throw new LinkError(where + 'function import requires a callable');
          const known = wasm.funcIndex(v);
          return known >= 0 ? known : wasm.hostFunc(m, i, v);
        }
        if (kind === 'memory' || kind === 'table') {
          if (!(v instanceof (kind === 'memory' ? Memory : Table)) || !ID.has(v)) throw new LinkError(where + kind + ' import must be a WebAssembly.' + (kind === 'memory' ? 'Memory' : 'Table'));
          return ID.get(v);
        }
        if (v instanceof Global && ID.has(v)) return ID.get(v);
        const bad = mutable || (type === 'i64' ? typeof v !== 'bigint' : type === 'i32' || type === 'f32' || type === 'f64' ? typeof v !== 'number'
          : type === 'funcref' && v !== null && wasm.funcIndex(v) < 0);
        if (bad) throw new LinkError(where + 'global import must be ' + (mutable ? 'a mutable WebAssembly.Global' : 'a value of its type or a WebAssembly.Global'));
        return wasm.globalNew(type, false, v);
      });
    };
    class Instance {
      constructor(module, imports) {
        const m = ids(module, Module), out = Object.create(null);
        for (const [name, kind, n] of wasm.instantiate(m, resolveImports(m, imports))) {
          const v = kind === 'function' ? wasm.func(n) : wrap(kind, kind === 'memory' ? Memory : kind === 'table' ? Table : Global, n);
          Object.defineProperty(out, name, { value: v, enumerable: true });
        }
        Object.defineProperty(this, 'exports', { value: Object.preventExtensions(out), enumerable: true });
      }
    }
    const compile = async (bytes) => new Module(bytes);
    const instantiate = async (source, imports) => {
      if (source instanceof Module) { await null; return new Instance(source, imports); }
      const module = new Module(source);
      await null;
      return { module, instance: new Instance(module, imports) };
    };
    const download = async (source) => {
      const r = await source;
      if (!(r instanceof G.Response)) throw new TypeError('WebAssembly: a Response is needed');
      if (!r.ok) throw new TypeError('WebAssembly: HTTP status code is not ok');
      const type = (r.headers.get('content-type') || '').trim().toLowerCase();
      if (type !== 'application/wasm') throw new TypeError("WebAssembly: Incorrect response MIME type. Expected 'application/wasm'.");
      return r.arrayBuffer();
    };
    const WebAssembly = {};
    Object.defineProperty(WebAssembly, Symbol.toStringTag, { value: 'WebAssembly', configurable: true });
    for (const [k, v] of Object.entries({
      Module, Instance, Memory, Table, Global, CompileError, LinkError, RuntimeError, compile, instantiate,
      validate(bytes) { bytes = bytesIn(bytes); try { new Module(bytes); return true; } catch (e) { if (e instanceof CompileError) return false; throw e; } },
      compileStreaming: async (source) => new Module(await download(source)),
      instantiateStreaming: async (source, imports) => instantiate(await download(source), imports),
    })) {
      value(WebAssembly, k, v);
      if (typeof v === 'function' && v.prototype && !(v.prototype instanceof Error)) {
        Object.defineProperty(v.prototype, Symbol.toStringTag, { value: 'WebAssembly.' + k, configurable: true });
      }
    }
    W('WebAssembly', WebAssembly);
  }
  // --- Streams (WHATWG): ReadableStream, WritableStream, TransformStream ----------------------------
  // In JavaScript over promises, as the standard describes them; fetch bodies, Blob.stream() and the
  // text encoding streams use them. Byte streams take BYOB readers too.
  const settle = () => { let resolve, reject; const promise = new Promise((a, b) => { resolve = a; reject = b; }); promise.catch(() => {}); return { promise, resolve, reject }; };
  // a rejected promise the engine does not report as unhandled before its caller can take it
  const rejected = (e) => { const d = settle(); d.reject(e); return d.promise; };
  const sizeOf = (strategy) => (strategy && typeof strategy.size === 'function' ? strategy.size : () => 1);
  const hwmOf = (strategy, def) => {
    const h = strategy && strategy.highWaterMark !== undefined ? Number(strategy.highWaterMark) : def;
    if (Number.isNaN(h) || h < 0) throw new RangeError('highWaterMark must be a non-negative number');
    return h;
  };
  const viewBytes = (v) => (v instanceof ArrayBuffer ? new Uint8Array(v) : new Uint8Array(v.buffer, v.byteOffset, v.byteLength));
  class CountQueuingStrategy {
    constructor({ highWaterMark } = {}) { this.highWaterMark = highWaterMark; }
    get size() { return () => 1; }
  }
  class ByteLengthQueuingStrategy {
    constructor({ highWaterMark } = {}) { this.highWaterMark = highWaterMark; }
    get size() { return (chunk) => chunk.byteLength; }
  }

  class ReadableStreamDefaultController {
    constructor() { throw new TypeError('Illegal constructor'); }
    get desiredSize() { const s = this._stream; return s._state === 'errored' ? null : s._state === 'closed' ? 0 : s._hwm - s._queueSize; }
    get byobRequest() { return null; }
    enqueue(chunk) {
      const s = this._stream;
      if (s._closeRequested || s._state !== 'readable') throw new TypeError('the stream is closed or closing');
      if (s._bytes) {
        if (!ArrayBuffer.isView(chunk) && !(chunk instanceof ArrayBuffer)) throw new TypeError('a byte stream takes ArrayBuffer views');
        chunk = viewBytes(chunk).slice();
      }
      const r = s._reader;
      if (r && r._requests.length && !r._byob) { r._requests.shift().resolve({ value: chunk, done: false }); }
      else if (r && r._requests.length && r._byob) { s._queue.push({ chunk, size: chunk.byteLength }); s._queueSize += chunk.byteLength; rsFillByob(s); }
      else {
        let size;
        try { size = s._bytes ? chunk.byteLength : Number(s._size(chunk)); } catch (e) { rsError(s, e); throw e; }
        s._queue.push({ chunk, size }); s._queueSize += size;
      }
      rsPull(s);
    }
    close() {
      const s = this._stream;
      if (s._closeRequested || s._state !== 'readable') throw new TypeError('the stream is closed or closing');
      s._closeRequested = true;
      if (!s._queue.length) rsClose(s);
    }
    error(e) { if (this._stream._state === 'readable') rsError(this._stream, e); }
  }
  const ReadableByteStreamController = ReadableStreamDefaultController;
  const newController = (s) => { const c = Object.create(ReadableStreamDefaultController.prototype); c._stream = s; return c; };

  function rsClose(s) {
    if (s._state !== 'readable') return;
    s._state = 'closed';
    const r = s._reader;
    if (r) { for (const q of r._requests.splice(0)) q.resolve({ value: r._byob ? q.empty : undefined, done: true }); r._closed.resolve(); }
  }
  function rsError(s, e) {
    if (s._state !== 'readable') return;
    s._state = 'errored'; s._error = e; s._queue = []; s._queueSize = 0;
    const r = s._reader;
    if (r) { for (const q of r._requests.splice(0)) q.reject(e); r._closed.reject(e); }
  }
  function rsPull(s) {
    if (!s._started || s._state !== 'readable' || s._closeRequested) return;
    const wanted = (s._reader && s._reader._requests.length > 0) || s._hwm - s._queueSize > 0;
    if (!wanted || !s._source.pull) return;
    if (s._pulling) { s._pullAgain = true; return; }
    s._pulling = true;
    let p;
    try { p = Promise.resolve(s._source.pull.call(s._sourceObj, s._controller)); } catch (e) { p = rejected(e); }
    p.then(() => { s._pulling = false; if (s._pullAgain) { s._pullAgain = false; rsPull(s); } }, (e) => rsError(s, e));
  }
  // takes queued chunks into a BYOB read's view
  function rsFillByob(s) {
    const r = s._reader;
    while (r && r._requests.length && s._queue.length) {
      const q = r._requests.shift();
      const dest = viewBytes(q.view);
      let n = 0;
      while (n < dest.length && s._queue.length) {
        const head = s._queue[0];
        const take = Math.min(dest.length - n, head.chunk.length);
        dest.set(head.chunk.subarray(0, take), n); n += take;
        if (take === head.chunk.length) s._queue.shift(); else head.chunk = head.chunk.subarray(take);
        s._queueSize -= take;
      }
      const Ctor = q.view.constructor === DataView ? DataView : q.view.constructor;
      const per = Ctor.BYTES_PER_ELEMENT || 1;
      q.resolve({ value: new Ctor(q.view.buffer, q.view.byteOffset, Math.floor(n / per)), done: false });
    }
    if (s._closeRequested && !s._queue.length) rsClose(s);
  }
  function rsCancel(s, reason) {
    s._disturbed = true;
    if (s._state === 'closed') return Promise.resolve();
    if (s._state === 'errored') return rejected(s._error);
    s._queue = []; s._queueSize = 0;
    rsClose(s);
    try { return Promise.resolve(s._source.cancel ? s._source.cancel.call(s._sourceObj, reason) : undefined).then(() => undefined); } catch (e) { return rejected(e); }
  }

  class ReadableStreamDefaultReader {
    constructor(stream) {
      if (!(stream instanceof ReadableStream)) throw new TypeError('not a ReadableStream');
      if (stream._reader) throw new TypeError('the stream is locked to a reader');
      this._stream = stream; this._requests = []; this._closed = settle(); this._byob = false;
      stream._reader = this;
      if (stream._state === 'closed') this._closed.resolve();
      else if (stream._state === 'errored') this._closed.reject(stream._error);
    }
    get closed() { return this._closed.promise; }
    read(view) {
      const s = this._stream;
      if (!s) return rejected(new TypeError('the reader was released'));
      s._disturbed = true;
      if (this._byob) {
        if (!ArrayBuffer.isView(view) || view.byteLength === 0) return rejected(new TypeError('read() takes a non-empty ArrayBuffer view'));
        const empty = new view.constructor(view.buffer, view.byteOffset, 0);
        if (s._state === 'closed') return Promise.resolve({ value: empty, done: true });
        if (s._state === 'errored') return rejected(s._error);
        const d = settle(); d.view = view; d.empty = empty;
        this._requests.push(d);
        rsFillByob(s); rsPull(s);
        return d.promise;
      }
      if (s._queue.length) {
        const { chunk, size } = s._queue.shift();
        s._queueSize -= size;
        if (s._closeRequested && !s._queue.length) rsClose(s); else rsPull(s);
        return Promise.resolve({ value: chunk, done: false });
      }
      if (s._state === 'closed') return Promise.resolve({ value: undefined, done: true });
      if (s._state === 'errored') return rejected(s._error);
      const d = settle();
      this._requests.push(d);
      rsPull(s);
      return d.promise;
    }
    cancel(reason) { return this._stream ? rsCancel(this._stream, reason) : rejected(new TypeError('the reader was released')); }
    releaseLock() {
      const s = this._stream;
      if (!s) return;
      const e = new TypeError('the reader was released');
      for (const q of this._requests.splice(0)) q.reject(e);
      if (s._state === 'readable') this._closed.reject(e); else { this._closed = settle(); this._closed.reject(e); }
      s._reader = null; this._stream = null;
    }
  }
  class ReadableStreamBYOBReader extends ReadableStreamDefaultReader {
    constructor(stream) {
      if (!(stream instanceof ReadableStream) || !stream._bytes) throw new TypeError('BYOB readers need a byte stream');
      super(stream); this._byob = true;
    }
  }

  class ReadableStream {
    constructor(source = {}, strategy = {}) {
      if (source === null) source = {};
      this._bytes = source.type === 'bytes';
      if (source.type !== undefined && !this._bytes) throw new RangeError(`unknown stream type ${source.type}`);
      this._state = 'readable'; this._queue = []; this._queueSize = 0; this._reader = null;
      this._closeRequested = false; this._pulling = false; this._pullAgain = false; this._started = false; this._disturbed = false;
      this._source = source; this._sourceObj = source;
      this._hwm = hwmOf(strategy, this._bytes ? 0 : 1);
      this._size = this._bytes ? null : sizeOf(strategy);
      this._controller = newController(this);
      let p;
      try { p = Promise.resolve(source.start ? source.start.call(source, this._controller) : undefined); } catch (e) { throw e; }
      p.then(() => { this._started = true; rsPull(this); }, (e) => rsError(this, e));
    }
    get locked() { return !!this._reader; }
    getReader({ mode } = {}) {
      if (mode === 'byob') return new ReadableStreamBYOBReader(this);
      if (mode !== undefined) throw new RangeError(`unknown reader mode ${mode}`);
      return new ReadableStreamDefaultReader(this);
    }
    cancel(reason) { return this._reader ? rejected(new TypeError('the stream is locked')) : rsCancel(this, reason); }
    pipeTo(dest, { preventClose = false, preventAbort = false, preventCancel = false, signal } = {}) {
      if (!(dest instanceof WritableStream)) return rejected(new TypeError('pipeTo takes a WritableStream'));
      if (this.locked || dest.locked) return rejected(new TypeError('a stream is locked'));
      const reader = this.getReader(), writer = dest.getWriter();
      let aborted = false;
      const done = settle();
      const finish = (err, isErr) => {
        reader.releaseLock(); writer.releaseLock();
        if (isErr) done.reject(err); else done.resolve();
      };
      if (signal) {
        const onAbort = () => {
          aborted = true;
          const reason = signal.reason !== undefined ? signal.reason : new DOMException('The operation was aborted.', 'AbortError');
          Promise.all([preventAbort ? null : writer.abort(reason).catch(() => {}), preventCancel ? null : reader.cancel(reason).catch(() => {})])
            .then(() => finish(reason, true));
        };
        if (signal.aborted) { onAbort(); return done.promise; }
        signal.addEventListener('abort', onAbort);
      }
      (async () => {
        let pending = Promise.resolve();
        try {
          for (;;) {
            await writer.ready;
            if (aborted) return;
            const { value, done: end } = await reader.read();
            if (aborted) return;
            if (end) break;
            pending = writer.write(value); pending.catch(() => {});
          }
        } catch (e) {
          if (aborted) return;
          if (this._state === 'errored') { if (!preventAbort) await writer.abort(e).catch(() => {}); }
          else if (!preventCancel) await reader.cancel(e).catch(() => {});
          finish(e, true); return;
        }
        try { await pending; if (!preventClose) await writer.close(); finish(); } catch (e) { finish(e, true); }
      })();
      return done.promise;
    }
    pipeThrough({ writable, readable }, options) {
      if (this.locked) throw new TypeError('the stream is locked');
      if (writable.locked) throw new TypeError('the writable side is locked');
      this.pipeTo(writable, options).catch(() => {});
      return readable;
    }
    tee() {
      const reader = this.getReader();
      let reading = false, canceled = [false, false], reasons = [], cancelDone = settle();
      const branches = [];
      const pull = () => {
        if (reading) return Promise.resolve();
        reading = true;
        reader.read().then(({ value, done }) => {
          reading = false;
          branches.forEach((b, i) => {
            if (canceled[i] || b._state !== 'readable' || b._closeRequested) return;
            if (done) b._controller.close();
            else b._controller.enqueue(i === 1 && this._bytes ? value.slice() : value);
          });
        }, (e) => { reading = false; branches.forEach((b) => rsError(b, e)); });
        return Promise.resolve();
      };
      const cancel = (i) => (reason) => {
        canceled[i] = true; reasons[i] = reason;
        if (canceled[0] && canceled[1]) reader.cancel(reasons).then(cancelDone.resolve, cancelDone.reject);
        return cancelDone.promise;
      };
      for (let i = 0; i < 2; i++) branches.push(new ReadableStream(this._bytes ? { type: 'bytes', pull, cancel: cancel(i) } : { pull, cancel: cancel(i) }));
      return branches;
    }
    values({ preventCancel = false } = {}) {
      const reader = this.getReader();
      return {
        next: () => reader.read().then((r) => { if (r.done) reader.releaseLock(); return r; }),
        return: (value) => {
          if (!reader._stream) return Promise.resolve({ value, done: true });
          const p = preventCancel ? Promise.resolve() : reader.cancel(value);
          reader.releaseLock();
          return p.then(() => ({ value, done: true }));
        },
        [Symbol.asyncIterator]() { return this; },
      };
    }
    [Symbol.asyncIterator](options) { return this.values(options); }
    static from(iterable) {
      if (iterable instanceof ReadableStream) return iterable;
      const it = iterable[Symbol.asyncIterator] ? iterable[Symbol.asyncIterator]() : iterable[Symbol.iterator]();
      return new ReadableStream({
        async pull(c) { const { value, done } = await it.next(); if (done) c.close(); else c.enqueue(await value); },
        async cancel(reason) { if (typeof it.return === 'function') await it.return(reason); },
      }, { highWaterMark: 0 });
    }
  }
  // all of a stream's chunks as bytes
  const readAllBytes = async (stream) => {
    const reader = stream.getReader(), chunks = [];
    let n = 0;
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      const b = typeof value === 'string' ? new Uint8Array(native.utf8Encode(value)) : viewBytes(value);
      chunks.push(b); n += b.length;
    }
    reader.releaseLock();
    const out = new Uint8Array(n);
    let o = 0;
    for (const c of chunks) { out.set(c, o); o += c.length; }
    return out;
  };
  const bytesStream = (bytes) => new ReadableStream({
    type: 'bytes',
    start(c) { if (bytes.length) c.enqueue(bytes); c.close(); },
  });

  class WritableStreamDefaultController {
    constructor() { throw new TypeError('Illegal constructor'); }
    get signal() { return this._abort.signal; }
    error(e) { wsError(this._stream, e); }
  }
  function wsError(s, e) {
    if (s._state === 'errored' || s._state === 'closed') return;
    s._state = 'errored'; s._error = e;
    if (s._writer) { s._writer._closed.reject(e); wsReady(s, e); }
  }
  // the writer's ready promise follows backpressure: pending writes at or past the high water mark
  function wsReady(s, err) {
    const w = s._writer;
    if (!w) return;
    if (err !== undefined) { if (w._readyPending) w._ready.reject(err); else { w._ready = settle(); w._ready.reject(err); } w._readyPending = false; return; }
    const pressure = s._hwm - s._pendingSize <= 0;
    if (pressure && !w._readyPending) { w._ready = settle(); w._readyPending = true; }
    else if (!pressure && w._readyPending) { w._ready.resolve(); w._readyPending = false; }
  }
  class WritableStreamDefaultWriter {
    constructor(stream) {
      if (!(stream instanceof WritableStream)) throw new TypeError('not a WritableStream');
      if (stream._writer) throw new TypeError('the stream is locked to a writer');
      this._stream = stream; this._closed = settle(); this._ready = settle(); this._readyPending = true;
      stream._writer = this;
      if (stream._state === 'errored') { this._closed.reject(stream._error); this._ready.reject(stream._error); this._readyPending = false; }
      else if (stream._state === 'closed') { this._closed.resolve(); this._ready.resolve(); this._readyPending = false; }
      else wsReady(stream);
      if (stream._state === 'writable' && !this._readyPending) this._ready.resolve();
    }
    get closed() { return this._closed.promise; }
    get ready() { return this._ready.promise; }
    get desiredSize() { const s = this._stream; if (!s) throw new TypeError('the writer was released'); return s._state === 'errored' ? null : s._state === 'closed' ? 0 : s._hwm - s._pendingSize; }
    write(chunk) {
      const s = this._stream;
      if (!s) return rejected(new TypeError('the writer was released'));
      if (s._state === 'errored') return rejected(s._error);
      if (s._state !== 'writable') return rejected(new TypeError('the stream is closing or closed'));
      let size;
      try { size = Number(s._size(chunk)); } catch (e) { wsError(s, e); return rejected(e); }
      s._pendingSize += size; wsReady(s);
      const p = s._chain.then(() => {
        if (s._state === 'errored') throw s._error;
        return s._sink.write ? s._sink.write.call(s._sinkObj, chunk, s._controller) : undefined;
      });
      s._chain = p.then(() => { s._pendingSize -= size; if (s._state === 'writable' || s._state === 'closing') wsReady(s); }, (e) => { wsError(s, e); });
      return p.then(() => undefined);
    }
    close() {
      const s = this._stream;
      if (!s) return rejected(new TypeError('the writer was released'));
      return s._close();
    }
    abort(reason) { return this._stream ? this._stream._abortWith(reason) : rejected(new TypeError('the writer was released')); }
    releaseLock() {
      const s = this._stream;
      if (!s) return;
      const e = new TypeError('the writer was released');
      this._closed = settle(); this._closed.reject(e); this._ready = settle(); this._ready.reject(e); this._readyPending = false;
      s._writer = null; this._stream = null;
    }
  }
  class WritableStream {
    constructor(sink = {}, strategy = {}) {
      if (sink === null) sink = {};
      if (sink.type !== undefined) throw new RangeError('WritableStream has no types');
      this._state = 'writable'; this._writer = null; this._pendingSize = 0;
      this._sink = sink; this._sinkObj = sink;
      this._hwm = hwmOf(strategy, 1); this._size = sizeOf(strategy);
      const c = Object.create(WritableStreamDefaultController.prototype);
      c._stream = this; c._abort = new AbortController();
      this._controller = c;
      let start;
      try { start = Promise.resolve(sink.start ? sink.start.call(sink, c) : undefined); } catch (e) { throw e; }
      this._chain = start.catch((e) => { wsError(this, e); });
    }
    get locked() { return !!this._writer; }
    getWriter() { return new WritableStreamDefaultWriter(this); }
    close() { return this._writer ? rejected(new TypeError('the stream is locked')) : this._close(); }
    abort(reason) { return this._writer ? rejected(new TypeError('the stream is locked')) : this._abortWith(reason); }
    _close() {
      if (this._state === 'errored') return rejected(this._error);
      if (this._state !== 'writable') return rejected(new TypeError('the stream is closing or closed'));
      this._state = 'closing';
      const p = this._chain.then(() => {
        if (this._state === 'errored') throw this._error;
        return this._sink.close ? this._sink.close.call(this._sinkObj) : undefined;
      }).then(() => {
        this._state = 'closed';
        if (this._writer) { this._writer._closed.resolve(); if (this._writer._readyPending) { this._writer._ready.resolve(); this._writer._readyPending = false; } }
      }, (e) => { this._state = 'writable'; wsError(this, e); throw e; });
      this._chain = p.catch(() => {});
      return p;
    }
    _abortWith(reason) {
      if (this._state === 'closed' || this._state === 'errored') return Promise.resolve();
      this._controller._abort.abort(reason);
      wsError(this, reason);
      try { return Promise.resolve(this._sink.abort ? this._sink.abort.call(this._sinkObj, reason) : undefined).then(() => undefined); } catch (e) { return rejected(e); }
    }
  }

  class TransformStreamDefaultController {
    constructor() { throw new TypeError('Illegal constructor'); }
    get desiredSize() { return this._readable._controller.desiredSize; }
    enqueue(chunk) { this._readable._controller.enqueue(chunk); }
    error(e) { rsError(this._readable, e); wsError(this._writable, e); }
    terminate() {
      const r = this._readable;
      if (r._state === 'readable' && !r._closeRequested) r._controller.close();
      wsError(this._writable, new TypeError('the transform stream was terminated'));
    }
  }
  class TransformStream {
    constructor(transformer = {}, writableStrategy = {}, readableStrategy = {}) {
      if (transformer === null) transformer = {};
      const c = Object.create(TransformStreamDefaultController.prototype);
      const started = settle();
      const call = (fn, ...args) => { try { return Promise.resolve(fn ? fn.apply(transformer, args) : undefined); } catch (e) { return rejected(e); } };
      this.readable = new ReadableStream({
        cancel: (reason) => { wsError(this.writable, reason); return call(transformer.cancel, reason); },
      }, { highWaterMark: hwmOf(readableStrategy, 0), size: readableStrategy.size });
      this.writable = new WritableStream({
        start: () => started.promise,
        write: (chunk) => (transformer.transform ? call(transformer.transform, chunk, c) : (c.enqueue(chunk), Promise.resolve()))
          .catch((e) => { rsError(this.readable, e); throw e; }),
        close: () => call(transformer.flush, c).then(() => {
          const r = this.readable;
          if (r._state === 'readable' && !r._closeRequested) r._controller.close();
        }, (e) => { rsError(this.readable, e); throw e; }),
        abort: (reason) => { rsError(this.readable, reason); return call(transformer.cancel, reason); },
      }, { highWaterMark: hwmOf(writableStrategy, 1), size: writableStrategy.size });
      c._readable = this.readable; c._writable = this.writable;
      call(transformer.start, c).then(started.resolve, (e) => { rsError(this.readable, e); started.reject(e); });
    }
  }
  class TextEncoderStream extends TransformStream {
    constructor() {
      const enc = new TextEncoder();
      super({ transform(chunk, c) { const b = enc.encode(String(chunk)); if (b.length) c.enqueue(b); } });
    }
    get encoding() { return 'utf-8'; }
  }
  class TextDecoderStream extends TransformStream {
    constructor(label = 'utf-8', options = {}) {
      const dec = new TextDecoder(label, options);
      super({
        transform(chunk, c) { const s = dec.decode(chunk, { stream: true }); if (s) c.enqueue(s); },
        flush(c) { const s = dec.decode(); if (s) c.enqueue(s); },
      });
      this._dec = dec;
    }
    get encoding() { return this._dec.encoding; }
    get fatal() { return this._dec.fatal; }
    get ignoreBOM() { return this._dec.ignoreBOM; }
  }
  for (const [name, C] of Object.entries({ ReadableStream, ReadableStreamDefaultReader, ReadableStreamBYOBReader,
    ReadableStreamDefaultController, ReadableByteStreamController, WritableStream, WritableStreamDefaultWriter,
    WritableStreamDefaultController, TransformStream, TransformStreamDefaultController, CountQueuingStrategy,
    ByteLengthQueuingStrategy, TextEncoderStream, TextDecoderStream })) W(name, C);
  // --- Intl (the engine has none): English only, enough for what players and sites format ---------
  if (typeof G.Intl !== 'object') {
    const LOCALE = 'en-US';
    const canon = (l) => { const v = Array.isArray(l) ? l : l === undefined ? [] : [l]; return v.map((x) => String(x).replace(/_/g, '-')); };
    // The English to use of what was asked for: [its name, its region]. Other languages get that of the US.
    const english = (locales) => {
      const asked = canon(locales).find((l) => /^en(-|$)/i.test(l)) || LOCALE;
      const region = (/-([A-Za-z]{2}|\d{3})(-|$)/.exec(asked) || [])[1];
      return [region ? 'en-' + region.toUpperCase() : /^en$/i.test(asked) ? 'en' : LOCALE, region ? region.toUpperCase() : 'US'];
    };
    const American = (r) => r === 'US' || r === 'PH';
    const CURRENCY = { USD: '$', EUR: '\u20ac', GBP: '\u00a3', JPY: '\u00a5', INR: '\u20b9', CNY: 'CN\u00a5', KRW: '\u20a9', CAD: 'CA$', AUD: 'A$', MXN: 'MX$', BRL: 'R$', NZD: 'NZ$',
      HKD: 'HK$', ILS: '\u20aa', VND: '\u20ab', TWD: 'NT$', PHP: '\u20b1', XCD: 'EC$', XAF: 'FCFA', XOF: 'F\u202fCFA', XPF: 'CFPF' };
    const NARROW = { SEK: 'kr', NOK: 'kr', DKK: 'kr', ISK: 'kr', PLN: 'z\u0142', RUB: '\u20bd', TRY: '\u20ba', THB: '\u0e3f', ZAR: 'R', NPR: 'Rs', PKR: 'Rs', IDR: 'Rp', CZK: 'K\u010d', HUF: 'Ft', SGD: '$', CLP: '$', UAH: '\u20b4', NGN: '\u20a6' };
    const OWN_DOLLAR = { AU: 'AUD', CA: 'CAD', NZ: 'NZD', SG: 'SGD' };
    const symbolOf = (cur, region, display) => {
      if (display === 'code') return cur;
      if (display === 'narrowSymbol') return (region === 'AU' && (cur === 'SEK' || cur === 'ISK') ? 'Kr' : '') || NARROW[cur] || (CURRENCY[cur] || cur).replace(/^(CN|CA|A|MX|NZ|HK|NT|EC)(?=[$\u00a5])/, '');
      if (OWN_DOLLAR[region] === cur) return '$';
      if (region === 'ZA' && cur === 'ZAR') return 'R';
      if (region === 'AU') return cur === 'XPF' ? 'CFP' : cur;
      if (cur === 'USD') return American(region) || region === 'IN' ? '$' : 'US$';
      if (cur === 'JPY') return American(region) ? '\u00a5' : 'JP\u00a5';
      return CURRENCY[cur] || cur;
    };
    const CURRENCY_NAMES = { USD: 'US dollar', EUR: 'euro', GBP: 'British pound', INR: 'Indian rupee', CAD: 'Canadian dollar', AUD: 'Australian dollar', NZD: 'New Zealand dollar', MXN: 'Mexican peso', NPR: 'Nepalese rupee',
      CHF: 'Swiss franc', HKD: 'Hong Kong dollar', SGD: 'Singapore dollar' }, SAME_NAMES = { JPY: 'Japanese yen', CNY: 'Chinese yuan', KRW: 'South Korean won' };
    const NO_CENTS = new Set('AFN ALL BIF CLP COP DJF GNF HUF IDR IQD IRR ISK JPY KMF KPW KRW LAK LBP MGA MMK PKR PYG RSD RWF SLL SOS SYP UGX VND VUV XAF XOF XPF YER'.split(' '));
    const MILLS = new Set(['BHD', 'JOD', 'KWD', 'LYD', 'OMR', 'TND']);
    const UNITS = { byte: 'byte', kilobyte: 'kB', megabyte: 'MB', gigabyte: 'GB', terabyte: 'TB', petabyte: 'PB', bit: 'bit', kilobit: 'kb', megabit: 'Mb', gigabit: 'Gb', terabit: 'Tb', second: 'sec', minute: 'min',
      hour: 'hr', day: 'day', week: 'wk', month: 'mth', year: 'yr', millisecond: 'ms', microsecond: '\u03bcs', nanosecond: 'ns', percent: '%', kilometer: 'km', meter: 'm', centimeter: 'cm', millimeter: 'mm', mile: 'mi', foot: 'ft', inch: 'in',
      yard: 'yd', celsius: '\u00b0C', fahrenheit: '\u00b0F', degree: 'deg', kilogram: 'kg', gram: 'g', pound: 'lb', ounce: 'oz', stone: 'st', liter: 'L', milliliter: 'mL', gallon: 'gal', 'fluid-ounce': 'fl oz', acre: 'ac', hectare: 'ha' };
    const NARROW_UNITS = { byte: 'B', second: 's', minute: 'm', hour: 'h', day: 'd', week: 'w', month: 'm', year: 'y', foot: '\u2032', inch: '\u2033', degree: '\u00b0' };
    // [" ", "km/h"] for a unit's name, how it is to be written, whether there is one of it
    const unitOf = (unit, display, one, region) => {
      if (unit === 'mile-per-hour' && display !== 'long') return [display === 'narrow' ? '' : ' ', 'mph'];
      if (unit === 'mile-per-gallon' && display !== 'long') return [display === 'narrow' ? '' : ' ', 'mpg'];
      const [a, b] = unit.split('-per-');
      const word = (u, single) => {
        if (display === 'long') {
          if (u === 'percent') return American(region) ? 'percent' : 'per cent';
          if (u === 'celsius' || u === 'fahrenheit') return `degree${single ? '' : 's'} ${u[0].toUpperCase()}${u.slice(1)}`;
          if (!American(region)) u = u.replace(/(met|lit)er$/, '$1re');
          return (single ? u : { foot: 'feet', inch: 'inches', stone: American(region) ? 'stones' : 'stone' }[u] || u + 's').replace('-', ' ');
        }
        if (display === 'narrow') return u === 'pound' && American(region) ? '#' : u === 'fahrenheit' && American(region) ? '\u00b0' : NARROW_UNITS[u] || UNITS[u] || u;
        const plural = ['day', 'week', 'month', 'year'].includes(u) || (region === 'AU' && ['second', 'minute', 'hour'].includes(u));
        return (UNITS[u] || u) + (plural && !single ? 's' : '');
      };
      if (b) return [display === 'narrow' ? '' : ' ', word(a, one) + (display === 'long' ? ' per ' + word(b, true) : '/' + ({ second: 's', hour: 'h', minute: 'min' }[b] || word(b, true)))];
      return [display === 'narrow' || (display !== 'long' && ['percent', 'celsius', 'fahrenheit'].includes(a)) ? '' : ' ', word(a, one)];
    };
    // A number as its digits d and the place p of the point: 0.d times ten to the p. Those it is written with,
    // so 1.005 is rounded as people expect.
    const digitsOf = (x) => {
      const m = /^(\d+)(?:\.(\d+))?(?:e([+-]?\d+))?$/.exec(String(x));
      let d = m[1] + (m[2] || ''), p = m[1].length + (+m[3] || 0);
      const lead = /^0*/.exec(d)[0].length;
      d = d.slice(lead).replace(/0+$/, ''); p -= lead;
      return d ? { d, p } : { d: '', p: 1 };
    };
    const roundTo = ({ d, p }, keep, mode, neg) => {
      if (!d || keep >= d.length) return { d, p };
      const half = keep < 0 ? -1 : d[keep] === '5' && keep + 1 === d.length ? 0 : d[keep] >= '5' ? 1 : -1;
      let head = keep > 0 ? d.slice(0, keep) : '';
      const odd = head !== '' && +head[head.length - 1] % 2 === 1;
      const up = { ceil: !neg, floor: neg, expand: true, trunc: false, halfCeil: half > 0 || (half === 0 && !neg), halfFloor: half > 0 || (half === 0 && neg), halfTrunc: half > 0, halfEven: half > 0 || (half === 0 && odd) }[mode] ?? half >= 0;
      if (up) {
        if (keep <= 0) return { d: '1', p: p - keep + 1 };
        let i = keep - 1;
        while (i >= 0 && head[i] === '9') --i;
        if (i < 0) return { d: '1', p: p + 1 };
        head = head.slice(0, i) + (+head[i] + 1);
      }
      head = head.replace(/0+$/, '');
      return head ? { d: head, p } : { d: '', p: 1 };
    };
    const oneOf = (o, k, list, usual) => {
      if (o[k] === undefined) return usual;
      const v = String(o[k]);
      if (!list.includes(v)) throw new RangeError(`Value ${v} out of range for Intl.NumberFormat options property ${k}`);
      return v;
    };
    const within = (o, k, min, max, usual) => {
      if (o[k] === undefined) return usual;
      const v = +o[k];
      if (!(v >= min && v <= max)) throw new RangeError(`${k} value is out of range.`);
      return Math.floor(v);
    };
    class NumberFormat {
      constructor(locales, o) {
        o = Object(o);
        [this._locale, this._region] = english(locales);
        const r = this._o = { style: oneOf(o, 'style', ['decimal', 'percent', 'currency', 'unit'], 'decimal') };
        if (r.style === 'currency') {
          if (o.currency === undefined) throw new TypeError('Currency code is required with currency style.');
          r.currency = String(o.currency).toUpperCase();
          if (!/^[A-Z]{3}$/.test(r.currency)) throw new RangeError(`Invalid currency code : ${o.currency}`);
          r.currencyDisplay = oneOf(o, 'currencyDisplay', ['code', 'symbol', 'narrowSymbol', 'name'], 'symbol');
          r.currencySign = oneOf(o, 'currencySign', ['standard', 'accounting'], 'standard');
        } else if (r.style === 'unit') {
          if (o.unit === undefined) throw new TypeError('Unit is required with unit style.');
          r.unit = String(o.unit);
          if (!r.unit.split('-per-').every((u) => UNITS[u])) throw new RangeError(`Invalid unit argument for Intl.NumberFormat() '${r.unit}'`);
          r.unitDisplay = oneOf(o, 'unitDisplay', ['short', 'narrow', 'long'], 'short');
        }
        const notation = oneOf(o, 'notation', ['standard', 'scientific', 'engineering', 'compact'], 'standard'), compact = notation === 'compact';
        const cents = r.style === 'currency' && notation === 'standard' ? (NO_CENTS.has(r.currency) ? 0 : MILLS.has(r.currency) ? 3 : 2) : 0;
        const usual = r.style === 'currency' ? cents : r.style === 'percent' || compact ? 0 : 3;
        r.minimumIntegerDigits = within(o, 'minimumIntegerDigits', 1, 21, 1);
        let priority = oneOf(o, 'roundingPriority', ['auto', 'morePrecision', 'lessPrecision'], 'auto');
        const sig = o.minimumSignificantDigits !== undefined || o.maximumSignificantDigits !== undefined, frac = o.minimumFractionDigits !== undefined || o.maximumFractionDigits !== undefined;
        let most = within(o, 'maximumFractionDigits', 0, 100), least = within(o, 'minimumFractionDigits', 0, 100);
        if (least === undefined) least = Math.min(cents, most ?? cents);
        else if (most === undefined) most = Math.max(usual, least);
        else if (least > most) throw new RangeError('maximumFractionDigits value is out of range.');
        if (most === undefined) most = Math.max(usual, least);
        if (sig) { r.minimumSignificantDigits = within(o, 'minimumSignificantDigits', 1, 21, 1); r.maximumSignificantDigits = within(o, 'maximumSignificantDigits', r.minimumSignificantDigits, 21, 21); }
        if (!sig || priority !== 'auto') { r.minimumFractionDigits = least; r.maximumFractionDigits = most; }
        if (compact && !sig && !frac) { Object.assign(r, { minimumFractionDigits: 0, maximumFractionDigits: 0, minimumSignificantDigits: 1, maximumSignificantDigits: 2 }); priority = 'morePrecision'; }
        let g = o.useGrouping;
        if (g === undefined) g = compact ? 'min2' : 'auto';
        else if (g === true) g = 'always';
        else if (!g) g = false;
        else if (g === 'true' || g === 'false') g = compact ? 'min2' : 'auto';
        else g = oneOf(o, 'useGrouping', ['min2', 'auto', 'always'], 'auto');
        r.useGrouping = g;
        r.notation = notation;
        if (compact) r.compactDisplay = oneOf(o, 'compactDisplay', ['short', 'long'], 'short');
        Object.assign(r, { signDisplay: oneOf(o, 'signDisplay', ['auto', 'never', 'always', 'exceptZero', 'negative'], 'auto'), roundingIncrement: 1,
          roundingMode: oneOf(o, 'roundingMode', ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'], 'halfExpand'),
          roundingPriority: priority, trailingZeroDisplay: oneOf(o, 'trailingZeroDisplay', ['auto', 'stripIfInteger'], 'auto') });
        const own = (n) => this.formatToParts(n).map((p) => p.value).join('');
        Object.defineProperty(this, 'format', { value: own, configurable: true });
      }
      // The number as it is written: its digits, how many of them follow the point at least.
      _round(n, neg) {
        const o = this._o, S = o.maximumSignificantDigits, F = o.maximumFractionDigits;
        let keep, least;
        if (S === undefined || (F !== undefined && (o.roundingPriority === 'morePrecision' ? n.p + F > S : n.p + F <= S))) { keep = n.p + F; least = o.minimumFractionDigits; }
        else { keep = S; least = -1; }
        const r = roundTo(n, keep, o.roundingMode, neg);
        if (least < 0) least = Math.max(0, o.minimumSignificantDigits - (r.d ? r.p : 1));
        return { d: r.d, p: r.p, least };
      }
      formatToParts(n) {
        const o = this._o, parts = [], put = (type, v) => parts.push({ type, value: v });
        const comma = this._region === 'ZA', long = o.compactDisplay === 'long' && o.style !== 'currency';
        const big = typeof n === 'bigint';
        const x = big ? n : typeof n === 'string' && /^\s*-?\d+(\.\d+)?\s*$/.test(n) ? n.trim() : +n;
        const nan = Number.isNaN(x), text = String(x), neg = !nan && (text[0] === '-' || Object.is(x, -0));
        const infinite = x === Infinity || x === -Infinity;
        let num = nan || infinite ? null : digitsOf(neg && text[0] === '-' ? text.slice(1) : text), exp = 0, suffix = '';
        if (num) {
          if (o.style === 'percent' && num.d) num.p += 2;
          const raw = num;
          if (o.notation === 'standard') num = this._round(raw, neg);
          else {
            // The power of ten taken out, looked at again when rounding gives the next one.
            const lakhs = this._region === 'IN';
            const power = (p) => {
              const e = p - 1;
              if (o.notation === 'scientific') return e;
              if (o.notation === 'engineering') return Math.floor(e / 3) * 3;
              if (lakhs) return e < 3 ? 0 : e < 5 ? 3 : e < 7 ? 5 : e < 12 ? 7 : 12;
              return e < 3 ? 0 : Math.min(12, Math.floor(e / 3) * 3);
            };
            for (let at = raw.d ? power(raw.p) : 0, tries = 0; ; ++tries) {
              num = this._round({ d: raw.d, p: raw.d ? raw.p - at : 1 }, neg); exp = at;
              const next = raw.d && num.d ? power(num.p + at) : at;
              if (next === at || tries > 1) break;
              at = next;
            }
            if (o.notation === 'compact' && exp) {
              suffix = long ? { 3: 'thousand', 5: 'lakh', 6: 'million', 7: 'crore', 9: 'billion', 12: lakhs ? 'lakh crore' : 'trillion' }[exp]
                : (lakhs ? { 3: 'K', 5: 'L', 7: 'Cr', 12: 'LCr' } : this._region === 'GB' ? { 3: 'k', 6: 'm', 9: 'bn', 12: 'tn' } : { 3: 'K', 6: 'M', 9: 'B', 12: 'T' })[exp];
            }
          }
        }
        const zero = num !== null && !num.d, sign = o.signDisplay;
        const minus = neg && (sign === 'auto' || sign === 'always' || ((sign === 'exceptZero' || sign === 'negative') && !zero));
        const plus = !neg && (sign === 'always' ? true : sign === 'exceptZero' ? !zero && !nan : false);
        const account = minus && o.currencySign === 'accounting' && o.currencyDisplay !== 'name';
        if (account) put('literal', '('); else if (minus) put('minusSign', '-'); else if (plus) put('plusSign', '+');
        if (o.style === 'currency' && o.currencyDisplay !== 'name') {
          const s = symbolOf(o.currency, this._region, o.currencyDisplay);
          put('currency', s);
          if (/\p{L}$/u.test(s) && !nan && !infinite) put('literal', '\u00a0');
        }
        let one = false;
        if (nan) put('nan', 'NaN');
        else if (infinite) put('infinity', '\u221e');
        else {
          let int = num.p > 0 ? num.d.slice(0, num.p).padEnd(num.p, '0') : '0', frac = num.d ? '0'.repeat(Math.max(0, -num.p)) + num.d.slice(Math.max(0, num.p)) : '';
          if (!num.d) int = '0';
          if (!(o.trailingZeroDisplay === 'stripIfInteger' && !frac)) frac = frac.padEnd(num.least, '0');
          one = int === '1' && !frac;
          int = int.padStart(o.minimumIntegerDigits, '0');
          const groups = [];
          if (o.useGrouping !== false && int.length >= (o.useGrouping === 'min2' ? 5 : 4)) {
            const step = this._region === 'IN' && o.currencySign !== 'accounting' ? 2 : 3;
            groups.unshift(int.slice(-3));
            for (let left = int.slice(0, -3); left; left = left.slice(0, -step)) groups.unshift(left.slice(-step));
          } else groups.push(int);
          groups.forEach((s, i) => { if (i) put('group', comma ? '\u00a0' : ','); put('integer', s); });
          if (frac) { put('decimal', comma ? ',' : '.'); put('fraction', frac); }
          if (o.notation === 'scientific' || o.notation === 'engineering') {
            put('exponentSeparator', this._region === 'AU' ? 'e' : 'E');
            if (exp < 0) put('exponentMinusSign', '-');
            put('exponentInteger', String(Math.abs(exp)));
          }
        }
        if (suffix) { if (long) put('literal', ' '); put('compact', suffix); }
        if (o.style === 'percent') put('percentSign', '%');
        if (o.style === 'currency' && o.currencyDisplay === 'name') {
          put('literal', ' ');
          put('currency', SAME_NAMES[o.currency] || (CURRENCY_NAMES[o.currency] ? CURRENCY_NAMES[o.currency] + (one ? '' : 's') : o.currency));
        }
        if (o.style === 'unit') {
          const [space, name] = unitOf(o.unit, o.unitDisplay, one, this._region);
          if (space) put('literal', space);
          put(name === '%' ? 'percentSign' : 'unit', name);
        }
        if (account) put('literal', ')');
        return parts;
      }
      formatRange(a, b) {
        const x = this.format(a), y = this.format(b), o = this._o;
        if (x === y) return '~' + x;
        if (o.style === 'percent' || (o.style === 'currency' && (American(this._region) || this._region === 'IN'))) return `${x} \u2013 ${y}`;
        if (o.style === 'decimal') return `${x}\u2013${y}`;
        const p = this.formatToParts(a), q = this.formatToParts(b), num = (l) => l.filter((v) => v.type !== 'currency' && v.type !== 'literal' && v.type !== 'unit').map((v) => v.value).join('');
        return o.style === 'currency' ? `${x}\u2013${num(q)}` : `${num(p)}\u2013${y}`;
      }
      resolvedOptions() {
        const o = this._o, out = { locale: this._locale, numberingSystem: 'latn' };
        for (const k of ['style', 'currency', 'currencyDisplay', 'currencySign', 'unit', 'unitDisplay', 'minimumIntegerDigits', 'minimumFractionDigits', 'maximumFractionDigits', 'minimumSignificantDigits', 'maximumSignificantDigits',
          'useGrouping', 'notation', 'compactDisplay', 'signDisplay', 'roundingIncrement', 'roundingMode', 'roundingPriority', 'trailingZeroDisplay']) if (o[k] !== undefined) out[k] = o[k];
        return out;
      }
      static supportedLocalesOf(l) { return canon(l); }
    }
    const MONTHS = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
    const DAYS = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
    // The clock of a zone at a time: [seconds east of UTC, "AEDT", summer]; the device's own without a name.
    const zoneAt = (zone, t) => {
      if (/^(utc|etc\/utc|gmt|etc\/gmt|utc0?)$/i.test(zone)) return [0, 'UTC', false];
      const m = /^([+-])(\d\d):?(\d\d)?$/.exec(zone);
      if (m) return [(m[1] === '-' ? -1 : 1) * (m[2] * 3600 + (m[3] || 0) * 60), '', false];
      const known = zone ? native.zoneTime(zone, Math.floor(t / 1000)) : null;
      return known || [-new Date(t).getTimezoneOffset() * 60, '', false];
    };
    const ZONE_NAMES = { EST: 'Eastern Standard Time', EDT: 'Eastern Daylight Time', CST: 'Central Standard Time', CDT: 'Central Daylight Time', MST: 'Mountain Standard Time', MDT: 'Mountain Daylight Time',
      PST: 'Pacific Standard Time', PDT: 'Pacific Daylight Time', AEST: 'Australian Eastern Standard Time', AEDT: 'Australian Eastern Daylight Time', ACST: 'Australian Central Standard Time',
      ACDT: 'Australian Central Daylight Time', AWST: 'Australian Western Standard Time', GMT: 'Greenwich Mean Time', BST: 'British Summer Time', CET: 'Central European Standard Time',
      CEST: 'Central European Summer Time', IST: 'India Standard Time', JST: 'Japan Standard Time', NZST: 'New Zealand Standard Time', NZDT: 'New Zealand Daylight Time', UTC: 'Coordinated Universal Time' };
    const DATE_KEYS = ['weekday', 'year', 'month', 'day'], TIME_KEYS = ['dayPeriod', 'hour', 'minute', 'second', 'fractionalSecondDigits'];
    class DateTimeFormat {
      constructor(locales, o = {}, only = '') {
        o = Object.assign({}, o);
        [this._locale, this._region] = english(locales);
        if (o.timeZone !== undefined) {
          o.timeZone = String(o.timeZone);
          if (!/^(utc|etc\/utc|gmt|[+-]\d\d(:?\d\d)?)$/i.test(o.timeZone) && native.zoneTime('Europe/London', 0) && !native.zoneTime(o.timeZone, 0)) throw new RangeError(`Invalid time zone specified: ${o.timeZone}`);
        }
        const us = this._region === 'US' || this._region === 'PH';
        const need = only === 'date' ? DATE_KEYS : only === 'time' ? TIME_KEYS : DATE_KEYS.concat(TIME_KEYS);
        if ((o.dateStyle || o.timeStyle) && DATE_KEYS.concat(TIME_KEYS).some((k) => o[k] !== undefined)) throw new TypeError("Can't set option " + DATE_KEYS.concat(TIME_KEYS).find((k) => o[k] !== undefined) + ' when ' + (o.dateStyle ? 'dateStyle' : 'timeStyle') + ' is used');
        const f = this._f = Object.assign({}, o);
        this._style = o.dateStyle || '';
        if (o.dateStyle || o.timeStyle) {
          const n = us || this._region === 'AU' ? 'numeric' : '2-digit';
          if (o.dateStyle) Object.assign(f, { full: { weekday: 'long', year: 'numeric', month: 'long', day: 'numeric' }, long: { year: 'numeric', month: 'long', day: 'numeric' },
            medium: { year: 'numeric', month: 'short', day: 'numeric' }, short: { year: us || this._region === 'AU' ? '2-digit' : 'numeric', month: n, day: us || this._region === 'AU' ? 'numeric' : n } }[o.dateStyle]);
          if (o.timeStyle) Object.assign(f, { hour: this._clock24(o) ? '2-digit' : 'numeric', minute: '2-digit' }, o.timeStyle === 'short' ? {} : { second: '2-digit' }, { full: { timeZoneName: 'long' }, long: { timeZoneName: 'short' } }[o.timeStyle]);
        } else if (!need.some((k) => o[k] !== undefined)) {
          if (only !== 'time') Object.assign(f, { year: 'numeric', month: us ? 'numeric' : '2-digit', day: us ? 'numeric' : '2-digit' });
          if (only) if (only !== 'date') Object.assign(f, { hour: 'numeric', minute: '2-digit', second: '2-digit' });
        }
        this._o = o;
        const own = (d) => this.formatToParts(d).map((p) => p.value).join('');
        Object.defineProperty(this, 'format', { value: own, configurable: true });
      }
      _clock24(o) { return o.hour12 !== undefined ? !o.hour12 : o.hourCycle ? /^h2/.test(o.hourCycle) : ['GB', 'IE', 'ZA'].includes(this._region); }
      formatToParts(d) {
        const t = d === undefined ? Date.now() : d instanceof Date ? d.getTime() : Number(d);
        if (isNaN(t) || Math.abs(t) > 8.64e15) throw new RangeError('Invalid time value');
        const o = this._f, us = this._region === 'US' || this._region === 'PH', AU = this._region === 'AU';
        const [offset, short] = zoneAt(o.timeZone || '', t);
        const at = new Date(t + offset * 1000), get = (k) => at['getUTC' + k]();
        const two = (n) => String(n).padStart(2, '0');
        const parts = [], put = (type, v) => parts.push({ type, value: v }), lit = (v) => put('literal', v);
        const month = get('Month'), day = o.day && (o.day === '2-digit' ? two(get('Date')) : String(get('Date')));
        const year = o.year && (o.year === '2-digit' ? two(get('FullYear') % 100) : String(get('FullYear')));
        const words = /^(long|short|narrow)$/.test(o.month);
        const name = words && (o.month === 'long' ? MONTHS[month] : o.month === 'narrow' ? MONTHS[month][0] : !us && month === 8 ? 'Sept' : AU && day && (month === 5 || month === 6) ? MONTHS[month] : MONTHS[month].slice(0, 3));
        if (o.weekday) put('weekday', o.weekday === 'long' ? DAYS[get('Day')] : o.weekday === 'narrow' ? DAYS[get('Day')][0] : DAYS[get('Day')].slice(0, 3));
        const date = [];
        if (words) {
          if (us) { date.push(['month', name]); if (day) date.push(' ', ['day', day]); if (year) date.push(day ? ', ' : ' ', ['year', year]); }
          else { if (day) date.push(['day', day], ' '); date.push(['month', name]); if (year) date.push(' ', ['year', year]); }
        } else {
          const pairs = !us && o.month && day && (!AU || (year && this._style !== 'short'));
          const m = o.month && ['month', o.month === '2-digit' || pairs ? two(month + 1) : String(month + 1)];
          const dd = day && ['day', pairs ? two(get('Date')) : day];
          for (const x of us ? [m, dd, year && ['year', year]] : [dd, m, year && ['year', year]]) if (x) { if (date.length) date.push('/'); date.push(x); }
        }
        if (o.weekday && date.length) lit(!words || us ? ', ' : AU ? (year && o.weekday === 'long' && !this._style ? ' ' : ', ') : year ? ', ' : ' ');
        for (const x of date) if (typeof x === 'string') lit(x); else put(x[0], x[1]);
        if (o.hour || o.minute || o.second || o.fractionalSecondDigits) {
          if (parts.length) lit(words && ((this._style === 'full' || this._style === 'long')) ? ' at ' : ', ');
          const h24 = this._clock24(o), h = get('Hours'), pm = h < 12 ? 'AM' : 'PM';
          const shown = h24 ? h : h % 12 || 12;
          if (o.hour) put('hour', o.hour === '2-digit' || h24 ? two(shown) : String(shown));
          if (o.minute) { if (o.hour) lit(':'); put('minute', o.hour || o.second ? two(get('Minutes')) : String(get('Minutes'))); }
          if (o.second) { if (o.hour || o.minute) lit(':'); put('second', o.hour || o.minute ? two(get('Seconds')) : String(get('Seconds'))); }
          if (o.fractionalSecondDigits) { if (o.second) lit('.'); put('fractionalSecond', String(get('Milliseconds')).padStart(3, '0').slice(0, o.fractionalSecondDigits)); }
          if (o.hour && !h24) { lit(' '); put('dayPeriod', us ? pm : pm.toLowerCase()); }
        }
        if (o.timeZoneName) {
          if (parts.length) lit(o.hour || o.minute || o.second ? ' ' : ', ');
          const m = Math.abs(offset) / 60, sign = offset < 0 ? '-' : '+', hours = Math.floor(m / 60), rest = Math.floor(m % 60);
          const gmt = offset ? `GMT${sign}${hours}${rest ? ':' + two(rest) : ''}` : 'GMT';
          const own = us ? /^([ECMP][SD]T|AK[SD]T|HST|UTC)$/ : AU ? /^(A[ECW][SD]T|UTC)$/ : /^(GMT|BST|CET|CEST|EET|EEST|WET|WEST|UTC)$/;
          const here = /^America|^US\/|^Pacific\/Honolulu|^UTC$|^Etc\//.test(o.timeZone || '') || !us;
          put('timeZoneName', o.timeZoneName === 'longOffset' ? (offset ? `GMT${sign}${two(hours)}:${two(rest)}` : 'GMT') : o.timeZoneName === 'shortOffset' ? gmt
            : o.timeZoneName.startsWith('long') ? (ZONE_NAMES[short] && !(short === 'IST' && offset !== 19800) && !(short === 'CST' && offset > 0) ? ZONE_NAMES[short] : gmt)
              : own.test(short) && here ? short : gmt);
        }
        return parts;
      }
      formatRange(a, b) { return this.format(a) === this.format(b) ? this.format(a) : `${this.format(a)} \u2013 ${this.format(b)}`; }
      formatRangeToParts(a, b) { return [...this.formatToParts(a).map((p) => ({ ...p, source: 'startRange' })), { type: 'literal', value: ' \u2013 ', source: 'shared' }, ...this.formatToParts(b).map((p) => ({ ...p, source: 'endRange' }))]; }
      resolvedOptions() {
        const o = this._f, out = { locale: this._locale, calendar: 'gregory', numberingSystem: 'latn', timeZone: this._o.timeZone || native.localZone() || 'UTC' };
        if (o.hour) Object.assign(out, { hourCycle: this._clock24(o) ? 'h23' : 'h12', hour12: !this._clock24(o) });
        for (const k of [...DATE_KEYS, ...TIME_KEYS, 'timeZoneName']) if (o[k] !== undefined && !this._o.dateStyle && !this._o.timeStyle) out[k] = o[k];
        for (const k of ['dateStyle', 'timeStyle']) if (this._o[k]) out[k] = this._o[k];
        return out;
      }
      static supportedLocalesOf(l) { return canon(l); }
    }
    class Collator {
      constructor(locales, o = {}) { this._o = Object.assign({ usage: 'sort', sensitivity: 'variant', numeric: false }, o); this.compare = this.compare.bind(this); }
      compare(a, b) {
        a = String(a); b = String(b);
        if (this._o.sensitivity === 'base' || this._o.sensitivity === 'accent') { a = a.toLowerCase(); b = b.toLowerCase(); }
        if (this._o.numeric) {
          const re = /(\d+)|(\D+)/g, x = a.toLowerCase().match(re) || [], y = b.toLowerCase().match(re) || [];
          for (let i = 0; i < Math.min(x.length, y.length); i++) {
            const n = /^\d/.test(x[i]) && /^\d/.test(y[i]) ? +x[i] - +y[i] : x[i] < y[i] ? -1 : x[i] > y[i] ? 1 : 0;
            if (n) return n < 0 ? -1 : 1;
          }
          if (x.length !== y.length) return x.length < y.length ? -1 : 1;
          return a === b ? 0 : a < b ? 1 : -1;
        }
        const la = a.toLowerCase(), lb = b.toLowerCase();
        if (la !== lb) return la < lb ? -1 : 1;
        return a < b ? 1 : a > b ? -1 : 0;  // lower case first, as ICU's root order
      }
      resolvedOptions() { return Object.assign({ locale: LOCALE, collation: 'default', ignorePunctuation: false }, this._o); }
      static supportedLocalesOf(l) { return canon(l); }
    }
    class PluralRules {
      constructor(locales, o) {
        o = Object(o);
        [this._locale, this._region] = english(locales);
        this._type = oneOf(o, 'type', ['cardinal', 'ordinal'], 'cardinal');
        this._n = new NumberFormat(locales, { ...o, style: 'decimal', useGrouping: false, signDisplay: 'never' });
      }
      select(n) {
        const s = this._n.formatToParts(+n).map((p) => p.value).join(''), x = +s;  // as it is written: "1.0 stars"
        if (this._type === 'ordinal') { const a = x % 10, b = x % 100; return a === 1 && b !== 11 ? 'one' : a === 2 && b !== 12 ? 'two' : a === 3 && b !== 13 ? 'few' : 'other'; }
        return s === '1' ? 'one' : 'other';
      }
      resolvedOptions() {
        const { style, useGrouping, signDisplay, numberingSystem, roundingIncrement, roundingMode, roundingPriority, trailingZeroDisplay, notation, ...rest } = this._n.resolvedOptions();
        return { locale: this._locale, type: this._type, notation, ...rest, locale: this._locale, pluralCategories: this._type === 'ordinal' ? ['few', 'one', 'two', 'other'] : ['one', 'other'], roundingIncrement, roundingMode, roundingPriority, trailingZeroDisplay };
      }
      static supportedLocalesOf(l) { return canon(l); }
    }
    class RelativeTimeFormat {
      constructor(locales, o) {
        o = Object(o);
        [this._locale, this._region] = english(locales);
        this._o = { style: oneOf(o, 'style', ['long', 'short', 'narrow'], 'long'), numeric: oneOf(o, 'numeric', ['always', 'auto'], 'always') };
        this._n = new NumberFormat(locales);
      }
      formatToParts(v, unit) {
        const u = String(unit).replace(/s$/, ''), us = American(this._region), style = this._o.style;
        const at = ['second', 'minute', 'hour', 'day', 'week', 'month', 'quarter', 'year'].indexOf(u);
        if (at < 0) throw new RangeError(`Invalid unit argument for format() '${unit}'`);
        v = +v;
        if (!Number.isFinite(v)) throw new RangeError(`Invalid time value`);
        if (this._o.numeric === 'auto') {
          const word = u === 'day' ? { '-1': 'yesterday', 0: 'today', 1: 'tomorrow' }[v] : u === 'second' ? (v === 0 ? 'now' : undefined)
            : at < 3 ? (v === 0 ? `this ${u}` : undefined) : { '-1': `last ${style === 'long' ? u : this._short(u, true)}`, 0: `this ${style === 'long' ? u : this._short(u, true)}`, 1: `next ${style === 'long' ? u : this._short(u, true)}` }[v];
          if (word) return [{ type: 'literal', value: word }];
        }
        const past = v < 0 || Object.is(v, -0), n = Math.abs(v), one = n === 1;
        const name = style === 'long' ? ` ${u}${one ? '' : 's'}` : style === 'narrow' && us ? ['s', 'm', 'h', 'd', 'w', 'mo', 'q', 'y'][at] : ' ' + this._short(u, one);
        const parts = this._n.formatToParts(n).map((p) => ({ ...p, unit: u }));
        return past ? [...parts, { type: 'literal', value: `${name} ago` }] : [{ type: 'literal', value: 'in ' }, ...parts, { type: 'literal', value: name }];
      }
      _short(u, one) {
        const s = { second: 'sec', minute: 'min', hour: 'hr', day: 'day', week: 'wk', month: 'mo', quarter: 'qtr', year: 'yr' }[u];
        const many = u === 'day' || (American(this._region) ? u === 'quarter' : this._region === 'CA' || (this._region === 'AU' && u !== 'month'));
        return s + (many && !one ? 's' : '') + (American(this._region) && u !== 'day' ? '.' : '');
      }
      format(v, unit) { return this.formatToParts(v, unit).map((p) => p.value).join(''); }
      resolvedOptions() { return Object.assign({ locale: this._locale }, this._o, { numberingSystem: 'latn' }); }
      static supportedLocalesOf(l) { return canon(l); }
    }
    class ListFormat {
      constructor(locales, o) {
        o = Object(o);
        [this._locale, this._region] = english(locales);
        this._o = { type: oneOf(o, 'type', ['conjunction', 'disjunction', 'unit'], 'conjunction'), style: oneOf(o, 'style', ['long', 'short', 'narrow'], 'long') };
      }
      formatToParts(list) {
        const a = [...list], { type, style } = this._o, us = American(this._region);
        for (const x of a) if (typeof x !== 'string') throw new TypeError('Iterable yielded ' + String(x) + ' which is not a string');
        const word = type === 'disjunction' ? 'or' : type === 'unit' || style === 'narrow' ? '' : style === 'short' && us ? '&' : 'and';
        const comma = type === 'unit' && style === 'narrow' ? ' ' : ', ';
        const out = [];
        a.forEach((x, i) => {
          if (i) out.push({ type: 'literal', value: i < a.length - 1 || !word ? comma : (a.length > 2 && us ? ', ' : ' ') + word + ' ' });
          out.push({ type: 'element', value: x });
        });
        return out;
      }
      format(list) { return this.formatToParts(list).map((p) => p.value).join(''); }
      resolvedOptions() { return Object.assign({ locale: this._locale }, this._o); }
      static supportedLocalesOf(l) { return canon(l); }
    }
    class Locale {
      constructor(tag) {
        const t = String(tag).replace(/_/g, '-'), [language, ...rest] = t.split('-');
        this.baseName = t; this.language = language.toLowerCase();
        this.region = rest.find((x) => /^[A-Za-z]{2}$|^\d{3}$/.test(x))?.toUpperCase();
        this.script = rest.find((x) => /^[A-Za-z]{4}$/.test(x));
      }
      toString() { return this.baseName; }
      maximize() { return this; }
      minimize() { return this; }
    }
    // English names of common languages, regions, scripts and currencies; others answer with their code
    const NAMES = {
      language: { ar: 'Arabic', bn: 'Bangla', cs: 'Czech', da: 'Danish', de: 'German', el: 'Greek', en: 'English', es: 'Spanish',
        fa: 'Persian', fi: 'Finnish', fil: 'Filipino', fr: 'French', he: 'Hebrew', hi: 'Hindi', hu: 'Hungarian', id: 'Indonesian',
        it: 'Italian', ja: 'Japanese', ko: 'Korean', ms: 'Malay', ne: 'Nepali', nl: 'Dutch', no: 'Norwegian', nb: 'Norwegian Bokm\u00e5l',
        pl: 'Polish', pt: 'Portuguese', ro: 'Romanian', ru: 'Russian', sk: 'Slovak', sv: 'Swedish', sw: 'Swahili', ta: 'Tamil',
        te: 'Telugu', th: 'Thai', tr: 'Turkish', uk: 'Ukrainian', ur: 'Urdu', vi: 'Vietnamese', zh: 'Chinese' },
      region: { AE: 'United Arab Emirates', AR: 'Argentina', AT: 'Austria', AU: 'Australia', BD: 'Bangladesh', BE: 'Belgium',
        BR: 'Brazil', CA: 'Canada', CH: 'Switzerland', CL: 'Chile', CN: 'China', CO: 'Colombia', CZ: 'Czechia', DE: 'Germany',
        DK: 'Denmark', EG: 'Egypt', ES: 'Spain', FI: 'Finland', FR: 'France', GB: 'United Kingdom', GR: 'Greece', HK: 'Hong Kong',
        HU: 'Hungary', ID: 'Indonesia', IE: 'Ireland', IL: 'Israel', IN: 'India', IT: 'Italy', JP: 'Japan', KE: 'Kenya',
        KR: 'South Korea', MX: 'Mexico', MY: 'Malaysia', NG: 'Nigeria', NL: 'Netherlands', NO: 'Norway', NP: 'Nepal',
        NZ: 'New Zealand', PH: 'Philippines', PK: 'Pakistan', PL: 'Poland', PT: 'Portugal', RO: 'Romania', RU: 'Russia',
        SA: 'Saudi Arabia', SE: 'Sweden', SG: 'Singapore', TH: 'Thailand', TR: 'T\u00fcrkiye', TW: 'Taiwan', UA: 'Ukraine',
        US: 'United States', VN: 'Vietnam', ZA: 'South Africa', '001': 'world', '150': 'Europe', '419': 'Latin America' },
      script: { Arab: 'Arabic', Cyrl: 'Cyrillic', Deva: 'Devanagari', Grek: 'Greek', Hans: 'Simplified Han', Hant: 'Traditional Han',
        Hebr: 'Hebrew', Jpan: 'Japanese', Kore: 'Korean', Latn: 'Latin', Thai: 'Thai' },
      currency: { USD: 'US Dollar', EUR: 'Euro', GBP: 'British Pound', JPY: 'Japanese Yen', INR: 'Indian Rupee', CNY: 'Chinese Yuan',
        KRW: 'South Korean Won', CAD: 'Canadian Dollar', AUD: 'Australian Dollar', NPR: 'Nepalese Rupee' },
    };
    class DisplayNames {
      constructor(locales, o = {}) {
        if (!o || !o.type) throw new TypeError('Intl.DisplayNames needs a type');
        this._o = { locale: LOCALE, style: o.style || 'long', type: o.type, fallback: o.fallback || 'code', languageDisplay: o.languageDisplay || 'dialect' };
      }
      of(code) {
        const c = String(code), t = this._o.type;
        let name;
        if (t === 'language') {
          const [lang, ...rest] = c.split(/[-_]/), base = NAMES.language[lang.toLowerCase()];
          const region = rest.find((x) => /^[A-Za-z]{2}$|^\d{3}$/.test(x));
          name = base && region ? `${base} (${NAMES.region[region.toUpperCase()] || region.toUpperCase()})` : base;
        } else if (t === 'region') name = NAMES.region[c.toUpperCase()];
        else if (t === 'script') name = NAMES.script[c[0].toUpperCase() + c.slice(1).toLowerCase()];
        else if (t === 'currency') name = NAMES.currency[c.toUpperCase()];
        return name !== undefined ? name : this._o.fallback === 'none' ? undefined : c;
      }
      resolvedOptions() { return Object.assign({}, this._o); }
      static supportedLocalesOf(l) { return canon(l); }
    }
    // graphemes (code points, with combining marks and joiners kept together), words and sentences
    class Segmenter {
      constructor(locales, o = {}) { this._o = { locale: LOCALE, granularity: o.granularity || 'grapheme' }; }
      segment(input) {
        const str = String(input), g = this._o.granularity;
        const re = g === 'word' ? /[\p{L}\p{N}_'\u2019]+|\s+|[^\p{L}\p{N}_\s]/gu
          : g === 'sentence' ? /[^.!?\u3002]+(?:[.!?\u3002]+\s*|$)|[.!?\u3002]+\s*/gu
          : /\P{M}\p{M}*(?:\u200d\P{M}\p{M}*)*|\p{M}+/gu;
        const out = [];
        for (const m of str.matchAll(re)) {
          if (!m[0]) continue;
          const seg = { segment: m[0], index: m.index, input: str };
          if (g === 'word') seg.isWordLike = /[\p{L}\p{N}]/u.test(m[0]);
          out.push(seg);
        }
        const segs = { [Symbol.iterator]: () => out[Symbol.iterator](), containing: (i = 0) => out.find((x) => i >= x.index && i < x.index + x.segment.length) };
        return segs;
      }
      resolvedOptions() { return Object.assign({}, this._o); }
      static supportedLocalesOf(l) { return canon(l); }
    }
    // These three may be called without new.
    const callable = (C) => {
      const F = function (...a) { return Reflect.construct(C, a, new.target || F); };
      Object.defineProperty(F, 'name', { value: C.name });
      F.prototype = C.prototype;
      value(C.prototype, 'constructor', F);
      F.supportedLocalesOf = C.supportedLocalesOf;
      return F;
    };
    W('Intl', {
      NumberFormat: callable(NumberFormat), DateTimeFormat: callable(DateTimeFormat), Collator: callable(Collator), PluralRules, RelativeTimeFormat, ListFormat, Locale, DisplayNames, Segmenter,
      getCanonicalLocales: canon,
      supportedValuesOf: (k) => ({ currency: Object.keys(CURRENCY), timeZone: ['Africa/Cairo', 'America/Chicago', 'America/Los_Angeles', 'America/New_York', 'America/Sao_Paulo', 'Asia/Kolkata', 'Asia/Shanghai', 'Asia/Tokyo', 'Australia/Sydney', 'Europe/Berlin', 'Europe/London', 'Europe/Paris', 'Pacific/Auckland', 'UTC'], unit: ['byte', 'second'] }[k] || []),
    });
    // what browsers build on Intl
    let nf;
    const local = function (l, o) { return (l === undefined && o === undefined ? nf ||= new NumberFormat() : new NumberFormat(l, o)).format(this.valueOf()); };
    value(Number.prototype, 'toLocaleString', local);
    value(BigInt.prototype, 'toLocaleString', local);
    value(Date.prototype, 'toLocaleDateString', function (l, o) { return isNaN(this) ? 'Invalid Date' : new DateTimeFormat(l, o || {}, 'date').format(this); });
    value(Date.prototype, 'toLocaleTimeString', function (l, o) { return isNaN(this) ? 'Invalid Date' : new DateTimeFormat(l, o || {}, 'time').format(this); });
    value(Date.prototype, 'toLocaleString', function (l, o) { return isNaN(this) ? 'Invalid Date' : new DateTimeFormat(l, o || {}, 'any').format(this); });
  }


  // crypto
  W('crypto', {
    getRandomValues(ta) {
      const bytes = new Uint8Array(native.random(ta.byteLength));
      new Uint8Array(ta.buffer, ta.byteOffset, ta.byteLength).set(bytes);
      return ta;
    },
    randomUUID() {
      const b = new Uint8Array(native.random(16));
      b[6] = (b[6] & 0x0f) | 0x40; b[8] = (b[8] & 0x3f) | 0x80;
      const h = [...b].map((x) => x.toString(16).padStart(2, '0')).join('');
      return `${h.slice(0, 8)}-${h.slice(8, 12)}-${h.slice(12, 16)}-${h.slice(16, 20)}-${h.slice(20)}`;
    },
  });
  // Secure: https, this device, and documents made by such a page (about:srcdoc, blob:).
  define(G, 'isSecureContext', () => {
    const url = /^http/.test(native.url()) ? native.url() : native.referrer();
    return /^https:|^http:\/\/(localhost|[^/:]*\.localhost|127\.\d+\.\d+\.\d+|\[::1\])([:/?#]|$)/i.test(url);
  });

  // crypto.subtle (secure pages only): hashes, HMAC, AES (CBC, CTR, GCM), PBKDF2 and HKDF, over
  // native.digest/hmac/pbkdf2/aes. Public-key algorithms are refused with NotSupportedError.
  const HASHES = ['SHA-1', 'SHA-256', 'SHA-384', 'SHA-512'];
  const HASH_SIZES = [20, 32, 48, 64];
  const HASH_BLOCKS = [64, 64, 128, 128];
  const keyBytes = new WeakMap();
  class CryptoKey { constructor(token) { if (token !== keyBytes) illegal(); } }
  W('CryptoKey', CryptoKey);
  const fails = (name, message) => new DOMException(message || 'The operation failed for an operation-specific reason', name);
  // what the caller may change afterwards is copied, and comes out as an ArrayBuffer of its own
  const copied = (v, what) => {
    if (v instanceof ArrayBuffer) return v.slice(0);
    if (ArrayBuffer.isView(v)) return v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength);
    throw new TypeError(`${what || 'data'} is not an ArrayBuffer or a view of one`);
  };
  const algorithmOf = (a) => {
    const o = typeof a === 'string' ? { name: a } : Object(a);
    if (o.name === undefined) throw new TypeError('Algorithm: name: Missing or not a string');
    const name = toStr(o.name).toUpperCase();
    return Object.assign({}, o, { name: { 'AES-CBC': 'AES-CBC', 'AES-CTR': 'AES-CTR', 'AES-GCM': 'AES-GCM' }[name] || name });
  };
  const hashOf = (h) => {
    if (h === undefined) throw new TypeError('Algorithm: hash: Missing or not an AlgorithmIdentifier');
    const i = HASHES.indexOf(algorithmOf(h).name);
    if (i < 0) throw fails('NotSupportedError', 'Unrecognized hash');
    return i;
  };
  const unsupported = (a) => fails('NotSupportedError', `Algorithm: ${a.name} is not supported`);
  const USAGES = ['encrypt', 'decrypt', 'sign', 'verify', 'deriveKey', 'deriveBits', 'wrapKey', 'unwrapKey'];
  const allowed = (name) => /^AES-(CBC|CTR|GCM)$/.test(name) ? ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey']
    : name === 'HMAC' ? ['sign', 'verify'] : name === 'PBKDF2' || name === 'HKDF' ? ['deriveKey', 'deriveBits'] : null;
  const makeKey = (bytes, algorithm, extractable, usages) => {
    const list = [...usages].map(toStr);
    for (const u of list) if (!USAGES.includes(u)) throw new TypeError(`'${u}' is not a valid KeyUsage`);
    const may = allowed(algorithm.name);
    if (list.some((u) => !may.includes(u))) throw fails('SyntaxError', 'Cannot create a key using the specified key usages.');
    if (!list.length) throw fails('SyntaxError', 'Usages cannot be empty when creating a key.');
    const key = new CryptoKey(keyBytes);
    keyBytes.set(key, bytes);
    const facts = { type: 'secret', extractable: !!extractable, algorithm, usages: USAGES.filter((u) => list.includes(u)) };
    for (const k in facts) Object.defineProperty(key, k, { value: facts[k], enumerable: true });
    return key;
  };
  const useKey = (key, name, usage) => {
    if (!keyBytes.has(key)) throw new TypeError("parameter is not of type 'CryptoKey'");
    if (key.algorithm.name !== name) throw fails('InvalidAccessError', 'key.algorithm does not match that of operation');
    if (!key.usages.includes(usage)) throw fails('InvalidAccessError', `key.usages does not permit this operation`);
    return keyBytes.get(key);
  };
  const aes = (a, key, data, usage) => {
    const raw = useKey(key, a.name, usage);
    const un = usage === 'decrypt' || usage === 'unwrapKey' ? 4 : 0;
    const none = new ArrayBuffer(0);
    let out;
    if (a.name === 'AES-CBC') {
      const iv = copied(a.iv, 'iv');
      if (iv.byteLength !== 16) throw fails('OperationError', 'algorithm.iv must contain exactly 16 bytes');
      out = native.aes(0 + un, raw, iv, data, 0, none);
    } else if (a.name === 'AES-CTR') {
      const counter = copied(a.counter, 'counter');
      if (counter.byteLength !== 16) throw fails('OperationError', 'algorithm.counter must be 16 bytes');
      if (!(a.length >= 1 && a.length <= 128)) throw fails('OperationError', 'algorithm.length must be between 1 and 128');
      if (a.length < 32 && Math.ceil(data.byteLength / 16) > 2 ** a.length) throw fails('OperationError', 'The counter would repeat');
      out = native.aes(1, raw, counter, data, a.length | 0, none);
    } else {
      const bits = a.tagLength === undefined ? 128 : a.tagLength;
      if (![32, 64, 96, 104, 112, 120, 128].includes(bits)) throw fails('OperationError', 'The tag length is invalid');
      const iv = copied(a.iv, 'iv');
      if (!iv.byteLength) throw fails('OperationError', 'algorithm.iv must not be empty');
      out = native.aes(2 + un, raw, iv, data, bits / 8, a.additionalData === undefined ? none : copied(a.additionalData, 'additionalData'));
    }
    if (out === null) throw fails('OperationError');
    return out;
  };
  const joined = (...parts) => {
    const out = new Uint8Array(parts.reduce((n, p) => n + p.byteLength, 0));
    let at = 0;
    for (const p of parts) { out.set(new Uint8Array(p), at); at += p.byteLength; }
    return out.buffer;
  };
  const derive = (a, key, bits, usage) => {
    const raw = useKey(key, a.name, usage);
    if (a.name !== 'PBKDF2' && a.name !== 'HKDF') throw unsupported(a);
    const h = hashOf(a.hash), salt = copied(a.salt, 'salt');
    if (bits === null || bits === undefined || bits % 8 || bits < 0) throw fails('OperationError', 'The length must be a multiple of 8');
    const size = bits / 8;
    if (a.name === 'PBKDF2') {
      if (!(a.iterations > 0)) throw fails('OperationError', 'PBKDF2 requires at least one iteration');
      return native.pbkdf2(h, raw, salt, a.iterations, size);
    }
    const info = copied(a.info, 'info');
    if (size > 255 * HASH_SIZES[h]) throw fails('OperationError', 'The length is too large for HKDF');
    const prk = native.hmac(h, salt, raw);
    let out = new ArrayBuffer(0), last = out;
    for (let i = 1; out.byteLength < size; i++) { last = native.hmac(h, prk, joined(last, info, new Uint8Array([i]).buffer)); out = joined(out, last); }
    return out.slice(0, size);
  };
  const base64url = (buf) => native.btoa(String.fromCharCode(...new Uint8Array(buf))).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
  const aesLength = (bits) => { if (![128, 192, 256].includes(bits)) throw fails('OperationError', 'AES key length must be 128, 192, or 256 bits'); return bits; };
  const hmacLength = (a) => { if (a.length === 0) throw fails('OperationError', 'HMAC key length must not be zero'); return a.length === undefined ? HASH_BLOCKS[hashOf(a.hash)] * 8 : a.length; };
  const importKey = (format, data, a, extractable, usages) => {
    if (!allowed(a.name)) throw unsupported(a);
    let bytes;
    if (format === 'raw') bytes = copied(data, 'key data');
    else if (format === 'jwk' && /^(AES|HMAC)/.test(a.name)) {
      if (!data || data.kty !== 'oct' || typeof data.k !== 'string') throw fails('DataError', 'The JWK is not a secret key');
      if (data.ext === false && extractable) throw fails('DataError', 'The JWK is not extractable');
      if (data.key_ops && [...usages].some((u) => !data.key_ops.includes(u))) throw fails('DataError', 'The JWK does not permit these usages');
      const s = native.atob(data.k.replace(/-/g, '+').replace(/_/g, '/'));
      bytes = Uint8Array.from(s, (c) => c.charCodeAt(0)).buffer;
    } else throw fails('NotSupportedError', `Unsupported import key format for ${a.name}`);
    const bits = bytes.byteLength * 8;
    if (a.name === 'HMAC') {
      const h = hashOf(a.hash);
      if (!bits) throw fails('DataError', 'HMAC key data must not be empty');
      return makeKey(bytes, { name: a.name, hash: { name: HASHES[h] }, length: bits }, extractable, usages);
    }
    if (a.name === 'PBKDF2' || a.name === 'HKDF') {
      if (extractable) throw fails('SyntaxError', `${a.name} keys must not be extractable`);
      return makeKey(bytes, { name: a.name }, false, usages);
    }
    if (![128, 192, 256].includes(bits)) throw fails('DataError', 'AES key data must be 128, 192 or 256 bits');
    return makeKey(bytes, { name: a.name, length: bits }, extractable, usages);
  };
  const exportKey = (format, key) => {
    if (!keyBytes.has(key)) throw new TypeError("parameter is not of type 'CryptoKey'");
    if (!key.extractable) throw fails('InvalidAccessError', 'key is not extractable');
    const bytes = keyBytes.get(key), a = key.algorithm;
    if (format === 'raw') return bytes.slice(0);
    if (format !== 'jwk') throw fails('NotSupportedError', `Unsupported export key format for ${a.name}`);
    return { alg: a.name === 'HMAC' ? 'HS' + a.hash.name.slice(4) : `A${a.length}${a.name.slice(4)}`, ext: true, k: base64url(bytes), key_ops: [...key.usages], kty: 'oct' };
  };
  const generateKey = (a, extractable, usages) => {
    if (!allowed(a.name) || a.name === 'PBKDF2' || a.name === 'HKDF') throw unsupported(a);
    const bits = a.name === 'HMAC' ? hmacLength(a) : aesLength(a.length);
    const algorithm = a.name === 'HMAC' ? { name: a.name, hash: { name: HASHES[hashOf(a.hash)] }, length: bits } : { name: a.name, length: bits };
    return makeKey(native.random(Math.ceil(bits / 8)), algorithm, extractable, usages);
  };
  const cipher = (usage) => (a, key, data) => {
    a = algorithmOf(a);
    if (!/^AES-(CBC|CTR|GCM)$/.test(a.name)) throw unsupported(a);
    return aes(a, key, copied(data), usage);
  };
  class SubtleCrypto {
    constructor() { illegal(); }
  }
  const subtleMethods = {
    digest(a, data) {
      a = algorithmOf(a);
      const h = HASHES.indexOf(a.name);
      if (h < 0) throw unsupported(a);
      return native.digest(h, copied(data));
    },
    encrypt: cipher('encrypt'),
    decrypt: cipher('decrypt'),
    sign(a, key, data) {
      a = algorithmOf(a);
      if (a.name !== 'HMAC') throw unsupported(a);
      const raw = useKey(key, a.name, 'sign');
      return native.hmac(HASHES.indexOf(key.algorithm.hash.name), raw, copied(data));
    },
    verify(a, key, signature, data) {
      a = algorithmOf(a);
      if (a.name !== 'HMAC') throw unsupported(a);
      const raw = useKey(key, a.name, 'verify');
      const want = new Uint8Array(native.hmac(HASHES.indexOf(key.algorithm.hash.name), raw, copied(data))), got = new Uint8Array(copied(signature, 'signature'));
      let differs = want.length ^ got.length;
      for (let i = 0; i < want.length; i++) differs |= want[i] ^ got[i];
      return differs === 0;
    },
    deriveBits(a, key, bits) { return derive(algorithmOf(a), key, bits, 'deriveBits'); },
    deriveKey(a, key, to, extractable, usages) {
      to = algorithmOf(to);
      const bits = to.name === 'HMAC' ? hmacLength(to) : /^AES-(CBC|CTR|GCM)$/.test(to.name) ? aesLength(to.length) : null;
      if (bits === null) throw unsupported(to);
      return importKey('raw', derive(algorithmOf(a), key, bits, 'deriveKey'), to, extractable, usages);
    },
    generateKey(a, extractable, usages) { return generateKey(algorithmOf(a), extractable, usages); },
    importKey(format, data, a, extractable, usages) { return importKey(toStr(format), data, algorithmOf(a), extractable, usages); },
    exportKey(format, key) { return exportKey(toStr(format), key); },
    wrapKey(format, key, wrapping, a) {
      const out = exportKey(toStr(format), key);
      return aes(algorithmOf(a), wrapping, format === 'jwk' ? native.utf8Encode(JSON.stringify(out)) : out, 'wrapKey');
    },
    unwrapKey(format, wrapped, wrapping, a, to, extractable, usages) {
      const raw = aes(algorithmOf(a), wrapping, copied(wrapped), 'unwrapKey');
      return importKey(toStr(format), format === 'jwk' ? JSON.parse(native.utf8Decode(raw)) : raw, algorithmOf(to), extractable, usages);
    },
  };
  for (const name in subtleMethods) {
    const run = subtleMethods[name];
    value(SubtleCrypto.prototype, name, { async [name](...args) {
      if (args.length < run.length) throw new TypeError(`${run.length} arguments required, but only ${args.length} present.`);
      return run(...args);
    } }[name]);
  }
  W('SubtleCrypto', SubtleCrypto);
  const subtle = Object.create(SubtleCrypto.prototype);
  define(G.crypto, 'subtle', () => (G.isSecureContext ? subtle : undefined));

  // Blob, File, FormData
  const bytesOf = (part) => {
    if (part instanceof Blob) return part._bytes;
    if (part instanceof ArrayBuffer) return new Uint8Array(part);
    if (ArrayBuffer.isView(part)) return new Uint8Array(part.buffer, part.byteOffset, part.byteLength);
    return new Uint8Array(native.utf8Encode(String(part)));
  };
  class Blob {
    constructor(parts = [], opts = {}) {
      const chunks = parts.map(bytesOf);
      const out = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0));
      let o = 0;
      for (const c of chunks) { out.set(c, o); o += c.length; }
      value(this, '_bytes', out);
      this.type = String(opts.type || '').toLowerCase();
    }
    get size() { return this._bytes.length; }
    slice(a = 0, b = this.size, type = '') { return new Blob([this._bytes.slice(a, b)], { type }); }
    text() { return Promise.resolve(native.utf8Decode(this._bytes)); }
    arrayBuffer() { return Promise.resolve(this._bytes.slice().buffer); }
    bytes() { return Promise.resolve(this._bytes.slice()); }
    stream() { return bytesStream(this._bytes.slice()); }
  }
  class File extends Blob {
    constructor(parts, name, opts = {}) { need(arguments, 2, 'File'); super(parts, opts); this.name = String(name); this.lastModified = opts.lastModified || Date.now(); }
  }
  class FileReader extends EventTarget {
    constructor() { super(); this.readyState = 0; this.result = null; this.error = null; }
    _read(blob, conv) {
      this.readyState = 1;
      native.post(() => {
        this.result = conv(blob._bytes, blob);
        this.readyState = 2;
        dispatch(this, new ProgressEvent('load'));
        dispatch(this, new ProgressEvent('loadend'));
      });
    }
    readAsText(b) { this._read(b, (x) => native.utf8Decode(x)); }
    readAsArrayBuffer(b) { this._read(b, (x) => x.slice().buffer); }
    readAsBinaryString(b) { this._read(b, (x) => { let s = ''; for (const c of x) s += String.fromCharCode(c); return s; }); }
    readAsDataURL(b) { this._read(b, (x, bl) => { let s = ''; for (const c of x) s += String.fromCharCode(c); return `data:${bl.type || 'application/octet-stream'};base64,${native.btoa(s)}`; }); }
    abort() {}
  }
  class FormData {
    constructor(form, by) { this._list = form && form.elements ? formFields(form, by) : []; }
    append(k, v) { this._list.push([String(k), v instanceof Blob ? v : String(v)]); }
    set(k, v) { this.delete(k); this.append(k, v); }
    get(k) { const p = this._list.find(([n]) => n === k); return p ? p[1] : null; }
    getAll(k) { return this._list.filter(([n]) => n === k).map(([, v]) => v); }
    has(k) { return this._list.some(([n]) => n === k); }
    delete(k) { this._list = this._list.filter(([n]) => n !== k); }
    entries() { return this._list[Symbol.iterator](); }
    keys() { return this._list.map(([k]) => k)[Symbol.iterator](); }
    values() { return this._list.map(([, v]) => v)[Symbol.iterator](); }
    forEach(cb, self) { this._list.forEach(([k, v]) => cb.call(self, v, k, this)); }
    [Symbol.iterator]() { return this.entries(); }
  }
  W('ValidityState', ValidityState);
  W('CanvasRenderingContext2D', CanvasRenderingContext2D); W('CanvasGradient', CanvasGradient); W('CanvasPattern', CanvasPattern); W('Path2D', Path2D);
  W('TextMetrics', TextMetrics); W('ImageData', ImageData); W('ImageBitmap', ImageBitmap); W('OffscreenCanvas', OffscreenCanvas); W('createImageBitmap', createImageBitmap);
  W('DOMMatrix', DOMMatrix); W('DOMMatrixReadOnly', DOMMatrix); W('DOMPoint', DOMPoint); W('DOMPointReadOnly', DOMPoint);
  W('Blob', Blob); W('File', File); W('FileReader', FileReader); W('FormData', FormData);

  // Request bodies as native.request takes them, with the content type they imply.
  const bodyOf = (body) => {
    if (body === undefined || body === null) return { data: null, type: null };
    if (typeof body === 'string') return { data: body, type: 'text/plain;charset=UTF-8' };
    if (body instanceof URLSearchParams) return { data: body.toString(), type: 'application/x-www-form-urlencoded;charset=UTF-8' };
    if (body instanceof Blob) return { data: body._bytes, type: body.type || null };
    if (body instanceof FormData) {
      const boundary = '----lwvFormBoundary' + Math.random().toString(16).slice(2);
      let s = '';
      for (const [k, v] of body._list) s += `--${boundary}\r\nContent-Disposition: form-data; name="${k}"\r\n\r\n${v}\r\n`;
      return { data: s + `--${boundary}--\r\n`, type: `multipart/form-data; boundary=${boundary}` };
    }
    if (body instanceof ArrayBuffer || ArrayBuffer.isView(body)) return { data: body, type: null };
    return { data: String(body), type: 'text/plain;charset=UTF-8' };
  };
  // blob: and data: URLs answer locally, as in browsers.
  const localResponse = (url) => {
    if (url.startsWith('blob:')) {
      const b = blobs.get(url);
      return b ? { status: 200, url, headers: [['content-type', b.type]], body: b._bytes.slice().buffer, error: null } : { status: 0, error: 'blob not found' };
    }
    if (url.startsWith('data:')) {
      const m = /^data:([^,]*?)(;base64)?,(.*)$/s.exec(url);
      if (!m) return { status: 0, error: 'bad data URL' };
      let bytes;
      if (m[2]) { const s = native.atob(m[3]); bytes = new Uint8Array(s.length); for (let i = 0; i < s.length; i++) bytes[i] = s.charCodeAt(i); }
      else bytes = new Uint8Array(native.utf8Encode(decodeURIComponent(m[3])));
      return { status: 200, url, headers: [['content-type', m[1] || 'text/plain']], body: bytes.buffer, error: null };
    }
    return null;
  };

  // Web Workers. new Worker(url): its script (blob:, data: or http) runs in a worker of the engine's, a
  // context of its own with timers, fetch, XHR and importScripts but no document; messages are copied
  // (structuredClone) and delivered as tasks. Transferred buffers are copied, not detached.
  const workerObjects = new Map();
  class Worker extends EventTarget {
    constructor(url, options = {}) {
      need(arguments, 1, 'Worker');
      super();
      let href;
      try { href = new URL(toStr(url), location.href).href; } catch (e) { throw new DOMException(`Worker: invalid URL ${url}`, 'SyntaxError'); }
      if (options && options.type === 'module') throw new TypeError('Worker: module workers are not supported');
      this.onmessage = null; this.onerror = null; this.onmessageerror = null;
      value(this, '_queue', []);
      value(this, '_id', 0);
      value(this, '_ended', false);
      const start = (code) => {
        if (this._ended) return;
        this._id = native.workerStart(href, code);
        workerObjects.set(this._id, this);
        for (const m of this._queue) native.workerPost(this._id, m);
        this._queue = null;
      };
      const local = localResponse(href);
      if (local) {
        if (local.status === 200) start(native.utf8Decode(local.body));
        else native.post(() => this._fail(`could not load ${href}`));
      } else {
        G.fetch(href).then((r) => (r.ok ? r.text() : Promise.reject(new Error(`HTTP ${r.status}`))))
          .then(start, (e) => this._fail(`could not load ${href}: ${e && e.message || e}`));
      }
    }
    postMessage(data, transfer) {
      if (this._ended) return;
      const p = pack(data, transfer);
      if (this._queue) this._queue.push(native.clone(p.packed));
      else native.workerPost(this._id, p.packed);
      handOver(p);
    }
    terminate() {
      if (this._ended) return;
      this._ended = true;
      if (this._id) { native.workerEnd(this._id); workerObjects.delete(this._id); }
    }
    _fail(message) {
      if (this._ended) return;
      dispatch(this, new ErrorEvent('error', { message, cancelable: true }));
    }
  }
  W('Worker', Worker);

  // Headers, Response, Request, fetch
  class Headers {
    constructor(init) {
      this._list = [];
      if (init instanceof Headers) this._list = init._list.map((p) => [...p]);
      else if (Array.isArray(init)) for (const [k, v] of init) this.append(k, v);
      else if (init) for (const k of Object.keys(init)) this.append(k, init[k]);
    }
    append(k, v) { this._list.push([String(k).toLowerCase(), String(v)]); }
    set(k, v) { this.delete(k); this.append(k, v); }
    get(k) { const v = this._list.filter(([n]) => n === String(k).toLowerCase()).map(([, x]) => x); return v.length ? v.join(', ') : null; }
    getSetCookie() { return []; }
    has(k) { return this._list.some(([n]) => n === String(k).toLowerCase()); }
    delete(k) { this._list = this._list.filter(([n]) => n !== String(k).toLowerCase()); }
    forEach(cb, self) { for (const [k, v] of this.entries()) cb.call(self, v, k, this); }
    entries() {
      const m = new Map();
      for (const [k, v] of this._list) if (k !== 'set-cookie') m.set(k, m.has(k) ? `${m.get(k)}, ${v}` : v);
      return [...m].sort()[Symbol.iterator]();
    }
    keys() { return [...this.entries()].map(([k]) => k)[Symbol.iterator](); }
    values() { return [...this.entries()].map(([, v]) => v)[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
  }
  const STATUS_TEXT = { 200: 'OK', 201: 'Created', 204: 'No Content', 206: 'Partial Content', 301: 'Moved Permanently', 302: 'Found', 304: 'Not Modified',
    400: 'Bad Request', 401: 'Unauthorized', 403: 'Forbidden', 404: 'Not Found', 429: 'Too Many Requests', 500: 'Internal Server Error', 502: 'Bad Gateway', 503: 'Service Unavailable' };
  class Response {
    constructor(body = null, init = {}) {
      const isStream = body instanceof ReadableStream;
      const b = isStream ? { data: null, type: null } : bodyOf(body);
      value(this, '_bytes', b.data === null ? new Uint8Array(0) : bytesOf(b.data));
      value(this, '_hasBody', isStream || b.data !== null);
      value(this, '_stream', isStream ? body : null);
      value(this, '_used', false);
      this.status = init.status === undefined ? 200 : init.status;
      this.statusText = init.statusText || STATUS_TEXT[this.status] || '';
      this.headers = new Headers(init.headers);
      if (b.type && !this.headers.has('content-type')) this.headers.set('content-type', b.type);
      this.url = init.url || '';
      this.redirected = !!init.redirected;
      this.type = init.type || 'basic';
    }
    get ok() { return this.status >= 200 && this.status < 300; }
    // the body as a stream: made on first use, so a body read with text() or json() never needs one
    get body() {
      if (!this._hasBody) return null;
      if (!this._stream) this._stream = bytesStream(this._bytes);
      return this._stream;
    }
    get bodyUsed() { return this._used || !!(this._stream && this._stream._disturbed); }
    _use() {
      if (this.bodyUsed) return Promise.reject(new TypeError('body already used'));
      if (this._stream && this._stream.locked) return Promise.reject(new TypeError('body is locked'));
      this._used = true;
      return this._stream ? readAllBytes(this._stream) : Promise.resolve(this._bytes);
    }
    text() { return this._use().then((b) => native.utf8Decode(b)); }
    json() { return this.text().then((t) => JSON.parse(t)); }
    arrayBuffer() { return this._use().then((b) => b.slice().buffer); }
    bytes() { return this._use().then((b) => b.slice()); }
    blob() { return this._use().then((b) => new Blob([b], { type: this.headers.get('content-type') || '' })); }
    formData() { return this.text().then((t) => { const f = new FormData(); for (const [k, v] of new URLSearchParams(t)) f.append(k, v); return f; }); }
    clone() {
      if (this.bodyUsed) throw new TypeError('body already used');
      let r;
      if (this._stream) { const [a, b] = this._stream.tee(); this._stream = a; r = new Response(b, this); }
      else { r = new Response(this._hasBody ? this._bytes : null, this); }
      r.url = this.url; r.redirected = this.redirected; r.type = this.type;
      return r;
    }
    static json(data, init = {}) { const r = new Response(JSON.stringify(data), init); r.headers.set('content-type', 'application/json'); return r; }
    static error() { const r = new Response(null, { status: 0 }); r.type = 'error'; return r; }
    static redirect(url, status = 302) { return new Response(null, { status, headers: { location: String(url) } }); }
  }
  class Request {
    constructor(input, init = {}) {
      need(arguments, 1, 'Request');
      const base = input instanceof Request ? input : null;
      this.url = base ? base.url : new URL(toStr(input), native.url()).href;
      this.method = String(init.method || (base && base.method) || 'GET').toUpperCase();
      this.headers = new Headers(init.headers || (base && base.headers));
      value(this, '_body', init.body !== undefined ? init.body : base ? base._body : null);
      this.credentials = init.credentials || 'same-origin';
      this.mode = init.mode || 'cors';
      this.cache = init.cache || (base && base.cache) || 'default';
      this.redirect = init.redirect || 'follow';
      this.referrer = init.referrer || 'about:client';
      this.signal = init.signal || (base && base.signal) || null;
    }
    clone() {
      if (this._body instanceof ReadableStream) { const [a, b] = this._body.tee(); this._body = a; const r = new Request(this); r._body = b; return r; }
      return new Request(this);
    }
    get body() {
      if (this._body === null || this._body === undefined) return null;
      if (!(this._body instanceof ReadableStream)) this._body = bytesStream(bytesOf(bodyOf(this._body).data || ''));
      return this._body;
    }
    get bodyUsed() { return !!(this._body instanceof ReadableStream && this._body._disturbed); }
    _bytesOut() { return this._body instanceof ReadableStream ? readAllBytes(this._body) : Promise.resolve(bytesOf(bodyOf(this._body).data || '')); }
    text() { return this._bytesOut().then((b) => native.utf8Decode(b)); }
    json() { return this.text().then(JSON.parse); }
    arrayBuffer() { return this._bytesOut().then((b) => b.slice().buffer); }
    bytes() { return this._bytesOut().then((b) => b.slice()); }
    blob() { return this._bytesOut().then((b) => new Blob([b], { type: this.headers.get('content-type') || '' })); }
  }
  const toResponse = (r, requestUrl) => {
    const res = new Response(r.body, { status: r.status, headers: r.headers, url: r.url });
    res.redirected = !!(r.url && requestUrl && r.url !== requestUrl);
    return res;
  };
  function fetch(input, init = {}) {
    let req;
    try { req = new Request(input, init); } catch (e) { return Promise.reject(e); }
    if (req.signal && req.signal.aborted) return Promise.reject(new DOMException('The operation was aborted.', 'AbortError'));
    const local = localResponse(req.url);
    if (local) return local.status ? Promise.resolve(toResponse(local, req.url)) : Promise.reject(new TypeError('Failed to fetch'));
    if (req._body instanceof ReadableStream) {
      return readAllBytes(req._body).then((bytes) => fetch(req.url, { method: req.method, headers: req.headers, body: bytes, signal: req.signal }));
    }
    const b = bodyOf(req._body);
    const headers = [...req.headers._list];
    if (b.type && !req.headers.has('content-type')) headers.push(['content-type', b.type]);
    return new Promise((resolve, reject) => {
      let id = 0, body = null, over = false;  // body: what gives the page the answer's as it comes
      const stop = (e) => { if (over) return; over = true; native.streamEnd(id); if (body) body.error(e); else reject(e); };
      if (req.signal) req.signal.addEventListener('abort', () => stop(req.signal.reason ?? new DOMException('The operation was aborted.', 'AbortError')));
      id = native.stream(req.method, req.url, headers, b.data, 'fetch', (r, bytes, ended, error) => {
        if (over) return;
        if (r) {
          if (!r.status) { over = true; reject(new TypeError('Failed to fetch')); return; }
          if (ended && !error) { over = true; r.body = bytes || new ArrayBuffer(0); resolve(toResponse(r, req.url)); return; }
          r.body = new ReadableStream({ start(c) { body = c; }, cancel() { over = true; native.streamEnd(id); } });
          resolve(toResponse(r, req.url));
        }
        if (bytes) body.enqueue(new Uint8Array(bytes));
        if (!ended) return;
        over = true;
        if (error) body.error(new TypeError('network error')); else body.close();
      }, req.cache);
    });
  }
  W('Headers', Headers); W('Response', Response); W('Request', Request); W('fetch', fetch);

  class DOMException extends Error {
    constructor(message = '', name = 'Error') { super(message); this.name = name; }
    get code() { return { IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4, InvalidCharacterError: 5, NoModificationAllowedError: 7, NotFoundError: 8, NotSupportedError: 9,
      InUseAttributeError: 10, InvalidStateError: 11, SyntaxError: 12, InvalidModificationError: 13, NamespaceError: 14, InvalidAccessError: 15, TypeMismatchError: 17, SecurityError: 18,
      NetworkError: 19, AbortError: 20, URLMismatchError: 21, QuotaExceededError: 22, TimeoutError: 23, InvalidNodeTypeError: 24, DataCloneError: 25 }[this.name] || 0; }
  }
  W('DOMException', DOMException);
  class AbortSignal extends EventTarget {
    constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; }
    throwIfAborted() { if (this.aborted) throw this.reason; }
    static abort(reason) { const c = new AbortController(); c.abort(reason); return c.signal; }
    static timeout(ms) { const c = new AbortController(); setTimeout(() => c.abort(new DOMException('timeout', 'TimeoutError')), ms); return c.signal; }
    static any(signals) { const c = new AbortController(); for (const s of signals) s.addEventListener('abort', () => c.abort(s.reason)); return c.signal; }
  }
  class AbortController {
    constructor() { this.signal = new AbortSignal(); }
    abort(reason = new DOMException('The operation was aborted.', 'AbortError')) {
      if (this.signal.aborted) return;
      this.signal.aborted = true;
      this.signal.reason = reason;
      dispatch(this.signal, new Event('abort'));
    }
  }
  W('AbortSignal', AbortSignal); W('AbortController', AbortController);

  // WebSocket
  eventClass('CloseEvent', Event, { wasClean: false, code: 0, reason: '' });
  const STATES = { CONNECTING: 0, OPEN: 1, CLOSING: 2, CLOSED: 3 };
  class WebSocket extends EventTarget {
    constructor(url, protocols = []) {
      need(arguments, 1, 'WebSocket');
      super();
      let u;
      try { u = new URL(toStr(url), location.href); } catch (e) { throw new DOMException(`The URL '${url}' is invalid.`, 'SyntaxError'); }
      const scheme = { 'http:': 'ws:', 'https:': 'wss:', 'ws:': 'ws:', 'wss:': 'wss:' }[u.protocol];
      if (!scheme) throw new DOMException(`The URL's scheme must be either 'http', 'https', 'ws', or 'wss'. '${u.protocol.slice(0, -1)}' is not allowed.`, 'SyntaxError');
      const list = (typeof protocols === 'string' ? [protocols] : [...protocols]).map(toStr);
      if (new Set(list).size !== list.length || list.some((p) => !/^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/.test(p))) throw new DOMException('The subprotocol is invalid.', 'SyntaxError');
      const href = scheme + u.href.slice(u.protocol.length).replace(/#.*$/, '');
      if (scheme === 'ws:' && location.protocol === 'https:' && !/^(localhost|127\.\d+\.\d+\.\d+|\[::1\])$/.test(u.hostname)) {
        throw new DOMException(`An insecure WebSocket connection may not be initiated from a page loaded over HTTPS.`, 'SecurityError');
      }
      for (const name of ['onopen', 'onmessage', 'onerror', 'onclose']) this[name] = null;
      value(this, '_s', { url: href, state: 0, protocol: '', type: 'blob', lost: 0 });
      const s = this._s, origin = u.origin.replace(/^http/, 'ws');
      const end = (code, reason, clean) => {
        s.state = 3;
        if (!clean) dispatch(this, new Event('error'));
        dispatch(this, new CloseEvent('close', { code, reason, wasClean: clean }));
      };
      s.id = native.socketOpen(href, list.join(', '), location.origin, (event, a, b, c) => {
        if (event === 'open') {
          if (s.state) return;
          s.state = 1; s.protocol = a;
          dispatch(this, new Event('open'));
        } else if (event === 'message') {
          if (s.state === 1) dispatch(this, new MessageEvent('message', { data: typeof a === 'string' || s.type === 'arraybuffer' ? a : new Blob([a]), origin }));
        } else if (s.early) end(1006, '', false);
        else end(a, b, c);
      });
      if (!s.id) native.post(() => end(1006, '', false));
    }
    get url() { return this._s.url; }
    get readyState() { return this._s.state; }
    get protocol() { return this._s.protocol; }
    get extensions() { return ''; }
    get bufferedAmount() { return this._s.lost + (this._s.state < 3 ? native.socketBuffered(this._s.id) : 0); }
    get binaryType() { return this._s.type; }
    set binaryType(v) { if (v === 'blob' || v === 'arraybuffer') this._s.type = v; }
    send(data) {
      const s = this._s;
      if (!arguments.length) throw new TypeError('1 argument required, but only 0 present.');
      if (!s.state) throw new DOMException('Still in CONNECTING state.', 'InvalidStateError');
      const binary = data instanceof ArrayBuffer || ArrayBuffer.isView(data) || data instanceof Blob;
      const out = binary ? bytesOf(data) : toStr(data);
      if (s.state === 1) native.socketSend(s.id, out);
      else s.lost += binary ? out.byteLength : native.utf8Encode(out).byteLength;
    }
    close(code, reason = '') {
      const s = this._s;
      if (code !== undefined && code !== 1000 && !(code >= 3000 && code <= 4999)) throw new DOMException(`The close code must be either 1000, or between 3000 and 4999. ${code} is neither.`, 'InvalidAccessError');
      if (native.utf8Encode(toStr(reason)).byteLength > 123) throw new DOMException('The message must not be greater than 123 bytes.', 'SyntaxError');
      if (s.state > 1) return;
      s.early = !s.state;  // before it opened: ends as a failed connection
      s.state = 2;
      native.socketClose(s.id, code === undefined ? (reason ? 1000 : 0) : code, toStr(reason));
    }
  }
  for (const k in STATES) for (const o of [WebSocket, WebSocket.prototype]) Object.defineProperty(o, k, { value: STATES[k], enumerable: true });
  W('WebSocket', WebSocket);

  // XMLHttpRequest
  class XMLHttpRequestEventTarget extends EventTarget {}
  class XMLHttpRequest extends XMLHttpRequestEventTarget {
    constructor() {
      super();
      this.readyState = 0; this.status = 0; this.statusText = ''; this.responseURL = ''; this.responseType = '';
      this.timeout = 0; this.withCredentials = false; this.upload = new XMLHttpRequestEventTarget();
      this._headers = []; this._resHeaders = []; this._parts = []; this._aborted = false; this._size = 0;
      for (const h of ['onreadystatechange', 'onload', 'onerror', 'onloadend', 'onloadstart', 'onprogress', 'onabort', 'ontimeout']) this[h] = null;
    }
    open(method, url, async = true) {
      this._method = String(method).toUpperCase();
      this._url = new URL(toStr(url), native.url()).href;
      this._async = async !== false;
      this._sent = false;
      this._over();
      this._headers = []; this._resHeaders = []; this._parts = []; this._size = 0;
      this.status = 0; this.statusText = ''; this.responseURL = '';
      this._aborted = false;
      this._state(1);
    }
    setRequestHeader(k, v) { this._headers.push([String(k), String(v)]); }
    overrideMimeType(t) { this._mime = t; }
    getResponseHeader(k) {
      const v = this._resHeaders.filter(([n]) => n === String(k).toLowerCase()).map(([, x]) => x);
      return v.length ? v.join(', ') : null;
    }
    getAllResponseHeaders() { return this._resHeaders.filter(([k]) => k !== 'set-cookie').map(([k, v]) => `${k}: ${v}\r\n`).join(''); }
    // the body so far, in one piece
    get _bytes() {
      if (this._parts.length > 1) {
        const all = new Uint8Array(this._size);
        let at = 0;
        for (const p of this._parts) { all.set(new Uint8Array(p), at); at += p.byteLength; }
        this._parts = [all.buffer];
      }
      return this._parts[0] || null;
    }
    _over(id = this._id) { this._id = 0; if (id) native.streamEnd(id); if (this._timer) { clearTimeout(this._timer); this._timer = 0; } }
    abort() { this._over(); this._aborted = true; const on = this.readyState > 1 || (this.readyState === 1 && this._sent); this.status = 0; this.statusText = ''; this._parts = []; this._size = 0; this._resHeaders = []; if (on && this.readyState < 4) { this._state(4); this._fire('abort'); this._fire('loadend'); } this.readyState = 0; }
    _state(n) { this.readyState = n; dispatch(this, new Event('readystatechange')); }
    _fire(t) {
      const length = this.getResponseHeader('content-encoding') ? NaN : parseInt(this.getResponseHeader('content-length'), 10);
      const total = this.readyState === 4 ? this._size : length >= this._size ? length : 0;
      dispatch(this, new ProgressEvent(t, { loaded: this._size, total, lengthComputable: total > 0 || this.readyState === 4 }));
    }
    _fail(what) {
      this._over();
      this.status = 0; this.statusText = ''; this._parts = []; this._size = 0; this._resHeaders = [];
      this._state(4);
      this._fire(what);
      this._fire('loadend');
    }
    _finish(r) { this._came(r, r.body, true, r.status ? null : r.error || 'failed'); }
    // As it comes: the answer's status and headers, a piece of its body, whether that was all. A handler may abort
    // it, or open it for another.
    _came(r, bytes, ended, error) {
      const id = this._id, mine = () => this._id === id && !this._aborted;
      if (this._aborted) return;
      if (r) {
        if (!r.status) { this._id = 0; this._fail('error'); return; }
        this.status = r.status;
        this.statusText = STATUS_TEXT[r.status] || '';
        this.responseURL = r.url;
        this._resHeaders = r.headers;
        this._state(2);
        if (!mine()) return;
      }
      if (bytes && bytes.byteLength) { this._parts.push(bytes); this._size += bytes.byteLength; }
      if ((bytes && bytes.byteLength) || (r && ended)) {
        this._state(3);
        if (mine()) this._fire('progress');
        if (!mine()) return;
      }
      if (!ended) return;
      if (error) { this._id = 0; this._fail('error'); return; }
      this._id = 0;
      this._over();
      this._state(4);
      if (this.readyState !== 4) return;
      this._fire('load');
      if (this.readyState === 4) this._fire('loadend');
    }
    send(body) {
      if (this.readyState !== 1) throw new DOMException('InvalidStateError', 'InvalidStateError');
      const b = bodyOf(this._method === 'GET' || this._method === 'HEAD' ? null : body);
      const headers = [...this._headers];
      if (b.type && !headers.some(([k]) => k.toLowerCase() === 'content-type')) headers.push(['Content-Type', b.type]);
      const local = localResponse(this._url);
      this._fire('loadstart');
      if (local) { native.post(() => this._finish(local)); return; }
      if (!this._async) { this._finish(native.requestSync(this._method, this._url, headers, b.data, 'xhr')); return; }
      this._sent = true;
      const id = this._id = native.stream(this._method, this._url, headers, b.data, 'xhr', (r, bytes, ended, error) => { if (this._id === id) this._came(r, bytes, ended, error); });
      if (this.timeout > 0) this._timer = setTimeout(() => { this._timer = 0; if (this._id === id) this._fail('timeout'); }, this.timeout);
    }
    get responseText() {
      if (this.responseType && this.responseType !== 'text') throw new DOMException('InvalidStateError', 'InvalidStateError');
      return this._bytes ? native.utf8Decode(this._bytes) : '';
    }
    get responseXML() { return null; }
    get response() {
      if (this.responseType === '' || this.responseType === 'text') return this.responseText;
      if (this.readyState !== 4 || !this._bytes) return null;
      switch (this.responseType) {
        case 'arraybuffer': return this._bytes;
        case 'blob': return new Blob([this._bytes], { type: this.getResponseHeader('content-type') || '' });
        case 'json': try { return JSON.parse(native.utf8Decode(this._bytes)); } catch (e) { return null; }
        case 'document': return null;
        default: return native.utf8Decode(this._bytes);
      }
    }
  }
  Object.assign(XMLHttpRequest, { UNSENT: 0, OPENED: 1, HEADERS_RECEIVED: 2, LOADING: 3, DONE: 4 });
  W('XMLHttpRequest', XMLHttpRequest); W('XMLHttpRequestEventTarget', XMLHttpRequestEventTarget);

  // Events a server sends, for as long as it likes; the connection is made again when it ends.
  class EventSource extends EventTarget {
    constructor(url, init = {}) {
      need(arguments, 1, 'EventSource');
      super();
      let u;
      try { u = new URL(toStr(url), native.url()); } catch (e) { throw new DOMException(`Failed to construct 'EventSource': Cannot open an EventSource to '${url}'. The URL is invalid.`, 'SyntaxError'); }
      for (const name of ['onopen', 'onmessage', 'onerror']) this[name] = null;
      value(this, '_s', { url: u.href, state: 0, credentials: !!(init && init.withCredentials), wait: 3000, last: '', id: 0, timer: 0 });
      this._connect();
    }
    get url() { return this._s.url; }
    get readyState() { return this._s.state; }
    get withCredentials() { return this._s.credentials; }
    close() { const s = this._s; s.state = 2; native.streamEnd(s.id); clearTimeout(s.timer); }
    _connect() {
      const s = this._s, headers = [['Accept', 'text/event-stream'], ['Cache-Control', 'no-cache']];
      if (s.last) headers.push(['Last-Event-ID', s.last]);
      const decoder = new TextDecoder();
      let rest = '', data = [], type = '', last = s.last, origin = '', cr = false;
      const line = (l) => {
        if (l === '') {
          s.last = last;
          if (data.length) dispatch(this, new MessageEvent(type || 'message', { data: data.join('\n'), origin, lastEventId: s.last }));
          data = []; type = '';
          return;
        }
        const at = l.indexOf(':'), name = at < 0 ? l : l.slice(0, at), v = at < 0 ? '' : l.slice(at + (l[at + 1] === ' ' ? 2 : 1));
        if (name === 'data') data.push(v);
        else if (name === 'event') type = v;
        else if (name === 'id') { if (!v.includes('\0')) last = v; }
        else if (name === 'retry' && /^\d+$/.test(v)) s.wait = Number(v);
      };
      const over = (again) => {
        if (s.state === 2) return;
        s.state = again ? 0 : 2;
        if (again) s.timer = setTimeout(() => this._connect(), s.wait);
        dispatch(this, new Event('error'));
      };
      const id = s.id = native.stream('GET', s.url, headers, null, 'fetch', (r, bytes, ended) => {
        if (s.state === 2 || s.id !== id) return;
        if (r) {
          if (!r.status) { over(true); return; }
          const kind = (r.headers.find(([k]) => k === 'content-type') || ['', ''])[1];
          if (r.status !== 200 || !/^text\/event-stream\s*(;|$)/i.test(kind)) { native.streamEnd(id); over(false); return; }
          origin = new URL(r.url).origin;
          s.state = 1;
          dispatch(this, new Event('open'));
        }
        if (bytes && s.state === 1) {
          let text = decoder.decode(bytes, { stream: true });
          if (cr && text[0] === '\n') text = text.slice(1);  // its \r ended the piece before
          if (text) cr = text.endsWith('\r');
          const lines = (rest + text).split(/\r\n|\n|\r/);
          rest = lines.pop();
          for (const l of lines) { line(l); if (s.state !== 1) return; }
        }
        if (ended) over(true);
      }, 'no-store');
    }
  }
  for (const [i, k] of ['CONNECTING', 'OPEN', 'CLOSED'].entries()) for (const o of [EventSource, EventSource.prototype]) Object.defineProperty(o, k, { value: i, enumerable: true });
  W('EventSource', EventSource);

  // Observers: nothing changes size or scrolls here; lazy loaders see everything as visible.
  // MutationObserver: the engine tells of each change (dom.cpp's mutation) once something observes; the
  // records go to the observers as a microtask.
  const observations = new WeakMap();  // node -> [{ observer, options }]
  const mutationObservers = new Map();  // observer -> { callback, records, nodes }, of those observing
  let mutationTask = false;
  class MutationRecord { constructor() { illegal(); } }
  class MutationObserver {
    #it;
    constructor(callback) {
      need(arguments, 1, 'MutationObserver');
      if (typeof callback !== 'function') throw new TypeError("Failed to construct 'MutationObserver': parameter 1 is not of type 'Function'.");
      this.#it = { callback, records: [], nodes: new Set() };
    }
    observe(node, options) {
      const o = { ...(options || {}) }, fail = (why) => { throw new TypeError(`Failed to execute 'observe' on 'MutationObserver': ${why}`); };
      if (!(node instanceof Node)) fail("parameter 1 is not of type 'Node'.");
      if (o.attributes === undefined && (o.attributeOldValue !== undefined || o.attributeFilter !== undefined)) o.attributes = true;
      if (o.characterData === undefined && o.characterDataOldValue !== undefined) o.characterData = true;
      if (!o.childList && !o.attributes && !o.characterData) fail("The options object must set at least one of 'attributes', 'characterData', or 'childList' to true.");
      if (o.attributeFilter) o.attributeFilter = [...o.attributeFilter].map(String);
      let list = observations.get(node);
      if (!list) observations.set(node, (list = []));
      const known = list.find((r) => r.observer === this);
      if (known) known.options = o; else list.push({ observer: this, options: o });
      this.#it.nodes.add(node);
      mutationObservers.set(this, this.#it);
      native.observeMutations(true);
    }
    disconnect() {
      for (const node of this.#it.nodes) observations.set(node, (observations.get(node) || []).filter((r) => r.observer !== this));
      this.#it.nodes.clear();
      this.#it.records = [];
      mutationObservers.delete(this);
      if (!mutationObservers.size) native.observeMutations(false);
    }
    takeRecords() { const r = this.#it.records; this.#it.records = []; return r; }
  }
  function mutated([type, target, added, removed, previousSibling, nextSibling, attributeName, oldValue]) {
    const told = new Map();  // observer -> whether it wants the old value
    for (let n = target; n; n = n.parentNode) {
      for (const { observer, options: o } of observations.get(n) || []) {
        if (n !== target && !o.subtree) continue;
        if (!o[type] || (type === 'attributes' && o.attributeFilter && !o.attributeFilter.includes(attributeName))) continue;
        const old = type === 'attributes' ? o.attributeOldValue : type === 'characterData' ? o.characterDataOldValue : false;
        told.set(observer, told.get(observer) || !!old);
      }
    }
    for (const [observer, old] of told) {
      const record = Object.create(MutationRecord.prototype);
      const set = (k, v) => Object.defineProperty(record, k, { value: v, enumerable: true, configurable: true });
      set('type', type); set('target', target); set('addedNodes', listOf(added.slice())); set('removedNodes', listOf(removed.slice()));
      set('previousSibling', previousSibling); set('nextSibling', nextSibling);
      set('attributeName', type === 'attributes' ? attributeName : null); set('attributeNamespace', null); set('oldValue', old ? oldValue : null);
      mutationObservers.get(observer)?.records.push(record);
    }
    if (told.size && !mutationTask) {
      mutationTask = true;
      Promise.resolve().then(() => {
        mutationTask = false;
        for (const [observer, it] of [...mutationObservers]) {
          const records = it.records;
          if (!records.length) continue;
          it.records = [];
          try { it.callback.call(observer, records, observer); } catch (e) { reportError(e); }
        }
      });
    }
  }
  // What is on screen of this document's viewport (laidOut keeps it); without layout, everything is seen.
  let seenPart = [0, 0, vw, vh];
  const intersectionObservers = new Set();
  class IntersectionObserverEntry { constructor() { illegal(); } }
  class IntersectionObserver {
    #it;
    constructor(callback, options = {}) {
      need(arguments, 1, 'IntersectionObserver');
      if (typeof callback !== 'function') throw new TypeError("Failed to construct 'IntersectionObserver': parameter 1 is not of type 'Function'.");
      const margin = toStr(options.rootMargin === undefined ? '0px' : options.rootMargin).trim().split(/\s+/).map((v) => /^(-?[\d.]+)(px|%)$/.exec(v === '0' ? '0px' : v));
      if (margin.some((m) => !m) || margin.length > 4) throw new DOMException("Failed to construct 'IntersectionObserver': rootMargin must be specified in pixels or percent.", 'SyntaxError');
      const [t, r = t, b = t, l = r] = margin;
      const thresholds = (Array.isArray(options.threshold) ? options.threshold : [options.threshold === undefined ? 0 : options.threshold]).map(Number).sort((x, y) => x - y);
      if (thresholds.some((v) => !(v >= 0 && v <= 1))) throw new RangeError("Failed to construct 'IntersectionObserver': Threshold values must be numbers between 0 and 1");
      this.#it = { callback, root: options.root || null, margin: [t, r, b, l], thresholds: thresholds.length ? thresholds : [0], seen: new Map(), records: [] };
    }
    get root() { return this.#it.root; }
    get rootMargin() { return this.#it.margin.map((m) => m[0]).join(' '); }
    get thresholds() { return this.#it.thresholds.slice(); }
    observe(el) {
      if (!(el instanceof Element)) throw new TypeError("Failed to execute 'observe' on 'IntersectionObserver': parameter 1 is not of type 'Element'.");
      if (this.#it.seen.has(el)) return;
      this.#it.seen.set(el, null);
      intersectionObservers.add(this);
      native.post(() => this._look());
    }
    unobserve(el) { this.#it.seen.delete(el); }
    disconnect() { this.#it.seen.clear(); this.#it.records = []; intersectionObservers.delete(this); }
    takeRecords() { const r = this.#it.records; this.#it.records = []; return r; }
    _look() {
      const it = this.#it, box = it.root instanceof Element ? rect(it.root) : new DOMRect(...seenPart);
      const by = (m, size) => (m[2] === '%' ? (m[1] * size) / 100 : +m[1]);
      const [t, r, b, l] = it.margin;
      const top = box.top - by(t, box.height), right = box.right + by(r, box.width), bottom = box.bottom + by(b, box.height), left = box.left - by(l, box.width);
      for (const [el, was] of it.seen) {
        const e = rect(el), there = el.isConnected && (!native.drawn || (native.layoutRect(el) || []).slice(0, 4).some((v) => v));
        const shows = native.drawn && there ? native.visibleBox(el, it.root instanceof Element ? it.root : null) : null;  // of it, where elements that scroll cut it
        const s = shows ? new DOMRect(...shows) : e;
        const x0 = Math.max(s.left, left), y0 = Math.max(s.top, top), x1 = Math.min(s.right, right), y1 = Math.min(s.bottom, bottom);
        const meets = !native.drawn ? el.isConnected : there && !!shows && x1 >= x0 && y1 >= y0;
        const at = !native.drawn ? e : meets ? new DOMRect(x0, y0, x1 - x0, y1 - y0) : new DOMRect();
        const area = e.width * e.height, ratio = !meets ? 0 : !native.drawn || !area ? 1 : (at.width * at.height) / area;
        const step = meets ? it.thresholds.filter((v) => ratio >= v).length : -1;
        if (step === was || (was === null && !native.drawn && !meets)) continue;
        it.seen.set(el, step);
        const entry = Object.create(IntersectionObserverEntry.prototype);
        for (const [k, v] of Object.entries({ time: native.now(), rootBounds: it.root || native.isTop ? new DOMRect(left, top, right - left, bottom - top) : null, boundingClientRect: e,
          intersectionRect: at, isIntersecting: step > 0 || (meets && it.thresholds[0] === 0), isVisible: false, intersectionRatio: ratio, target: el })) Object.defineProperty(entry, k, { value: v, enumerable: true, configurable: true });
        it.records.push(entry);
      }
      if (it.records.length) { const records = this.takeRecords(); try { it.callback.call(this, records, this); } catch (e) { reportError(e); } }
    }
  }
  W('IntersectionObserver', IntersectionObserver); W('IntersectionObserverEntry', IntersectionObserverEntry);
  // An entry per observed element, at first and as its size changes: its content box (inside padding and border) and border box,
  // in each of the forms pages read (contentRect, contentBoxSize, borderBoxSize, device pixels).
  const resizeEntry = (el) => {
    const r = rect(el);
    let pl = 0, pt = 0, pr = 0, pb = 0;
    try {
      const cs = getComputedStyle(el), n = (k) => parseFloat(cs.getPropertyValue(k)) || 0;
      pl = n('padding-left') + n('border-left-width'); pr = n('padding-right') + n('border-right-width');
      pt = n('padding-top') + n('border-top-width'); pb = n('padding-bottom') + n('border-bottom-width');
    } catch (e) {}
    const w = Math.max(0, r.width - pl - pr), h = Math.max(0, r.height - pt - pb);
    const size = (inlineSize, blockSize) => Object.freeze([Object.freeze({ inlineSize, blockSize })]);
    const dpr = G.devicePixelRatio || 1;
    return { target: el, contentRect: new DOMRectReadOnly(pl, pt, w, h), contentBoxSize: size(w, h),
      borderBoxSize: size(r.width, r.height), devicePixelContentBoxSize: size(Math.round(w * dpr), Math.round(h * dpr)) };
  };
  const resizeObservers = new Set();
  class ResizeObserver {
    #it;
    constructor(callback) {
      need(arguments, 1, 'ResizeObserver');
      if (typeof callback !== 'function') throw new TypeError("Failed to construct 'ResizeObserver': parameter 1 is not of type 'Function'.");
      this.#it = { callback, sizes: new Map() };
    }
    observe(el) {
      if (!(el instanceof Element)) throw new TypeError("Failed to execute 'observe' on 'ResizeObserver': parameter 1 is not of type 'Element'.");
      this.#it.sizes.delete(el);
      this.#it.sizes.set(el, null);
      resizeObservers.add(this);
      native.post(() => this._look());
    }
    unobserve(el) { this.#it.sizes.delete(el); }
    disconnect() { this.#it.sizes.clear(); resizeObservers.delete(this); }
    _look() {
      const entries = [];
      for (const [el, was] of this.#it.sizes) {
        const r = rect(el), now = `${r.width} ${r.height}`;  // its box first: what its styles say takes longer
        if (was !== null && was.box === now) continue;
        const entry = resizeEntry(el), size = `${entry.contentRect.width} ${entry.contentRect.height}`;
        this.#it.sizes.set(el, { box: now, size });
        if (was === null || was.size !== size) entries.push(entry);
      }
      if (entries.length) { try { this.#it.callback.call(this, entries, this); } catch (e) { reportError(e); } }
    }
  }
  W('MutationRecord', MutationRecord); W('MutationObserver', MutationObserver); W('WebKitMutationObserver', MutationObserver);
  W('ResizeObserver', ResizeObserver);
  W('PerformanceObserver', class { constructor() {} observe() {} disconnect() {} static get supportedEntryTypes() { return []; } });

  // The page's own marks and measures, and the entry of its navigation.
  const marks = [];
  class PerformanceEntry { constructor() { illegal(); } toJSON() { return { ...this }; } }
  class PerformanceMark extends PerformanceEntry {}
  class PerformanceMeasure extends PerformanceEntry {}
  class PerformanceNavigationTiming extends PerformanceEntry {}
  const entry = (C, o) => { const e = Object.create(C.prototype); for (const k in o) Object.defineProperty(e, k, { value: o[k], enumerable: true }); return e; };
  const loaded = Date.now(), timeline = { fetchStart: 0, domInteractive: 0, domContentLoadedEventStart: 0, domContentLoadedEventEnd: 0, domComplete: 0, loadEventStart: 0, loadEventEnd: 0 };
  const navigationEntry = () => entry(PerformanceNavigationTiming, { name: G.location ? G.location.href : '', entryType: 'navigation', startTime: 0, duration: timeline.loadEventEnd, initiatorType: 'navigation', type: 'navigate', redirectCount: 0, ...timeline });
  const entries = () => [navigationEntry(), ...marks].sort((a, b) => a.startTime - b.startTime);
  const timeOf = (at, other) => {
    if (typeof at === 'number') return at;
    if (at === undefined) return other;
    const m = marks.filter((x) => x.entryType === 'mark' && x.name === String(at)).pop();
    if (m) return m.startTime;
    if (at in timeline || at === 'navigationStart') return timeline[at] || 0;
    throw new DOMException(`Failed to execute 'measure' on 'Performance': The mark '${at}' does not exist.`, 'SyntaxError');
  };
  const clearOf = (type) => (name) => { for (let i = marks.length; i--;) if (marks[i].entryType === type && (name === undefined || marks[i].name === String(name))) marks.splice(i, 1); };
  W('PerformanceEntry', PerformanceEntry); W('PerformanceMark', PerformanceMark); W('PerformanceMeasure', PerformanceMeasure); W('PerformanceNavigationTiming', PerformanceNavigationTiming);
  W('performance', {
    now: () => native.now(), timeOrigin: Date.now() - native.now(),
    timing: { navigationStart: loaded, get fetchStart() { return loaded; }, domLoading: loaded, unloadEventStart: 0, unloadEventEnd: 0, redirectStart: 0, redirectEnd: 0, connectStart: loaded, connectEnd: loaded, domainLookupStart: loaded, domainLookupEnd: loaded, requestStart: loaded, responseStart: loaded, responseEnd: loaded,
      ...Object.fromEntries(['domInteractive', 'domContentLoadedEventStart', 'domContentLoadedEventEnd', 'domComplete', 'loadEventStart', 'loadEventEnd'].map((k) => [k, loaded])) },
    navigation: { type: 0, redirectCount: 0 },
    mark(name, o = {}) {
      const m = entry(PerformanceMark, { name: String(name), entryType: 'mark', startTime: o.startTime ?? native.now(), duration: 0, detail: o.detail ?? null });
      marks.push(m);
      return m;
    },
    measure(name, from, to) {
      const o = from && typeof from === 'object' ? from : { start: from, end: to };
      const end = o.end !== undefined ? timeOf(o.end) : o.duration !== undefined && o.start !== undefined ? timeOf(o.start) + o.duration : native.now();
      const start = o.start !== undefined ? timeOf(o.start) : o.duration !== undefined ? end - o.duration : 0;
      const m = entry(PerformanceMeasure, { name: String(name), entryType: 'measure', startTime: start, duration: end - start, detail: o.detail ?? null });
      marks.push(m);
      return m;
    },
    clearMarks: clearOf('mark'), clearMeasures: clearOf('measure'), clearResourceTimings() {}, setResourceTimingBufferSize() {},
    getEntries: entries, getEntriesByType: (t) => entries().filter((m) => m.entryType === t), getEntriesByName: (n, t) => entries().filter((m) => m.name === n && (t === undefined || m.entryType === t)),
    memory: { jsHeapSizeLimit: native.memory(true), totalJSHeapSize: 20000000, usedJSHeapSize: 15000000 },
    toJSON() { return { timeOrigin: this.timeOrigin, timing: this.timing, navigation: this.navigation }; },
  });

  // Constructors that make elements.
  W('Image', function Image(w, h) { if (!new.target) throw new TypeError("Failed to construct 'Image': Please use the 'new' operator."); const el = document.createElement('img'); if (w !== undefined) el.width = w; if (h !== undefined) el.height = h; return el; });
  W('Audio', function Audio(src) { if (!new.target) throw new TypeError("Failed to construct 'Audio': Please use the 'new' operator."); const el = document.createElement('audio'); if (src !== undefined) el.src = src; return el; });
  W('Option', function Option(text, val, defaultSelected, selected) {
    const el = document.createElement('option');
    if (text !== undefined) el.text = text;
    if (val !== undefined) el.value = val;
    if (defaultSelected) el.defaultSelected = true;
    if (selected) el.selected = true;
    return el;
  });

  // --- XML documents (DOMParser with an XML type): DASH manifests, TTML, VAST. The HTML parser would
  // lowercase their names and mis-nest self-closing tags, so they get a small DOM of their own here.
  const XML_ENTITIES = { lt: '<', gt: '>', amp: '&', quot: '"', apos: "'" };
  const xmlText = (t) => t.replace(/&(#x[0-9a-f]+|#\d+|\w+);/gi, (m, e) =>
    e[0] === '#' ? String.fromCodePoint(e[1] === 'x' || e[1] === 'X' ? parseInt(e.slice(2), 16) : +e.slice(1)) : (XML_ENTITIES[e] ?? m));
  const xmlEscape = (t, attr) => String(t).replace(attr ? /[&<"]/g : /[&<>]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
  class XmlNode {
    constructor(type, name, doc) { this.nodeType = type; this.nodeName = name; this.ownerDocument = doc; this.parentNode = null; this.childNodes = arrOf([]); }
    get parentElement() { return this.parentNode && this.parentNode.nodeType === 1 ? this.parentNode : null; }
    get firstChild() { return this.childNodes[0] || null; }
    get lastChild() { return this.childNodes[this.childNodes.length - 1] || null; }
    get nextSibling() { const p = this.parentNode; return p ? p.childNodes[p.childNodes.indexOf(this) + 1] || null : null; }
    get previousSibling() { const p = this.parentNode; return p ? p.childNodes[p.childNodes.indexOf(this) - 1] || null : null; }
    hasChildNodes() { return this.childNodes.length > 0; }
    get textContent() { return this.nodeType === 3 || this.nodeType === 4 || this.nodeType === 8 ? this.data : this.childNodes.map((c) => (c.nodeType === 8 ? '' : c.textContent)).join(''); }
    set textContent(v) { if (this.nodeType === 3 || this.nodeType === 4) { this.data = String(v); return; } this.childNodes.length = 0; if (v !== '') this.appendChild(new XmlText(String(v), this.ownerDocument)); }
    get nodeValue() { return this.nodeType === 3 || this.nodeType === 4 || this.nodeType === 8 ? this.data : null; }
    appendChild(c) { if (c.parentNode) c.parentNode.removeChild(c); c.parentNode = this; this.childNodes.push(c); return c; }
    removeChild(c) { const i = this.childNodes.indexOf(c); if (i >= 0) { this.childNodes.splice(i, 1); c.parentNode = null; } return c; }
    insertBefore(c, ref) { if (!ref) return this.appendChild(c); if (c.parentNode) c.parentNode.removeChild(c); c.parentNode = this; this.childNodes.splice(this.childNodes.indexOf(ref), 0, c); return c; }
    cloneNode(deep) {
      const n = Object.assign(Object.create(Object.getPrototypeOf(this)), this, { parentNode: null, childNodes: arrOf([]) });
      if (this.attributes) n.attributes = attrList(this.attributes.map((a) => Object.assign({}, a)));
      if (deep) for (const c of this.childNodes) n.appendChild(c.cloneNode(true));
      return n;
    }
    _walk(fn) { for (const c of this.childNodes) if (c.nodeType === 1) { fn(c); c._walk(fn); } }
    getElementsByTagName(name) { const out = []; this._walk((e) => { if (name === '*' || e.nodeName === name) out.push(e); }); return listOf(out); }
    getElementsByTagNameNS(ns, name) {
      const out = []; this._walk((e) => { if ((ns === '*' || e.namespaceURI === ns) && (name === '*' || e.localName === name)) out.push(e); }); return listOf(out);
    }
    // selectors: names, *, [attr] and [attr="v"], joined by descendant spaces and child >, in groups
    querySelectorAll(sel) {
      const one = (part) => { const m = /^([\w:.-]+|\*)?((?:\[[^\]]+\])*)$/.exec(part.trim()); if (!m) throw new DOMException(`'${sel}' is not a valid selector`, 'SyntaxError');
        const attrs = [...(m[2] || '').matchAll(/\[([\w:.-]+)(?:=["']?([^"'\]]*)["']?)?\]/g)];
        return (e) => (!m[1] || m[1] === '*' || e.nodeName === m[1] || e.localName === m[1]) && attrs.every(([, a, v]) => (v === undefined ? e.hasAttribute(a) : e.getAttribute(a) === v)); };
      const out = new Set();
      for (const group of String(sel).split(',')) {
        const steps = group.trim().split(/\s*(>)\s*|\s+/).filter((x) => x !== undefined && x !== '');
        const tests = []; let child = false;
        for (const t of steps) { if (t === '>') { child = true; continue; } tests.push({ test: one(t), child }); child = false; }
        const matches = (e, i) => {
          if (!tests[i].test(e)) return false;
          if (i === 0) return true;
          for (let p = e.parentNode; p && p.nodeType === 1; p = p.parentNode) { if (matches(p, i - 1)) return true; if (tests[i].child) return false; }
          return false;
        };
        this._walk((e) => { if (matches(e, tests.length - 1)) out.add(e); });
      }
      const all = []; this._walk((e) => { if (out.has(e)) all.push(e); });
      return listOf(all);
    }
    querySelector(sel) { return this.querySelectorAll(sel)[0] || null; }
    lookupNamespaceURI(prefix) {
      for (let e = this; e && e.nodeType === 1; e = e.parentNode) { const v = e.getAttribute(prefix ? `xmlns:${prefix}` : 'xmlns'); if (v !== null) return v; }
      return null;
    }
  }
  const attrList = (arr) => {
    arrOf(arr);
    value(arr, 'getNamedItem', (n) => arr.find((a) => a.name === n) || null);
    value(arr, 'getNamedItemNS', (ns, n) => arr.find((a) => a.localName === n && (ns == null || a.namespaceURI === ns)) || null);
    return arr;
  };
  class XmlText extends XmlNode { constructor(data, doc, cdata) { super(cdata ? 4 : 3, cdata ? '#cdata-section' : '#text', doc); this.data = data; } get wholeText() { return this.data; } }
  class XmlComment extends XmlNode { constructor(data, doc) { super(8, '#comment', doc); this.data = data; } }
  class XmlElement extends XmlNode {
    constructor(name, doc) {
      super(1, name, doc); this.tagName = name; this.attributes = attrList([]);
      const c = name.indexOf(':'); this.prefix = c > 0 ? name.slice(0, c) : null; this.localName = c > 0 ? name.slice(c + 1) : name; this.namespaceURI = null;
    }
    getAttribute(n) { const a = this.attributes.find((x) => x.name === n); return a ? a.value : null; }
    getAttributeNS(ns, n) { const a = this.attributes.find((x) => x.localName === n && (ns == null || ns === '' ? !x.namespaceURI : x.namespaceURI === ns)); return a ? a.value : null; }
    hasAttribute(n) { return this.attributes.some((x) => x.name === n); }
    hasAttributeNS(ns, n) { return this.getAttributeNS(ns, n) !== null; }
    hasAttributes() { return this.attributes.length > 0; }
    getAttributeNames() { return this.attributes.map((a) => a.name); }
    setAttribute(n, v) {
      const a = this.attributes.find((x) => x.name === n);
      if (a) { a.value = a.nodeValue = a.textContent = String(v); return; }
      const c = n.indexOf(':');
      this.attributes.push({ name: n, nodeName: n, value: String(v), nodeValue: String(v), textContent: String(v), nodeType: 2,
        localName: c > 0 ? n.slice(c + 1) : n, prefix: c > 0 ? n.slice(0, c) : null, namespaceURI: null, ownerElement: this });
    }
    removeAttribute(n) { const i = this.attributes.findIndex((x) => x.name === n); if (i >= 0) this.attributes.splice(i, 1); }
    get children() { return listOf(this.childNodes.filter((c) => c.nodeType === 1), 'HTMLCollection'); }
    get childElementCount() { return this.children.length; }
    get firstElementChild() { return this.children[0] || null; }
    get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
    get nextElementSibling() { for (let n = this.nextSibling; n; n = n.nextSibling) if (n.nodeType === 1) return n; return null; }
    get previousElementSibling() { for (let n = this.previousSibling; n; n = n.previousSibling) if (n.nodeType === 1) return n; return null; }
    get innerHTML() { return this.childNodes.map(xmlSerialize).join(''); }
    get outerHTML() { return xmlSerialize(this); }
    matches(sel) { return [...this.ownerDocument.querySelectorAll(sel)].includes(this); }
    closest(sel) { const all = [...this.ownerDocument.querySelectorAll(sel)]; for (let e = this; e && e.nodeType === 1; e = e.parentNode) if (all.includes(e)) return e; return null; }
  }
  class XmlDocument extends XmlNode {
    constructor(type) { super(9, '#document', null); this.ownerDocument = null; this.contentType = type; this.xmlVersion = '1.0'; }
    get documentElement() { return this.childNodes.find((c) => c.nodeType === 1) || null; }
    createElement(n) { return new XmlElement(String(n), this); }
    createElementNS(ns, n) { const e = new XmlElement(String(n), this); e.namespaceURI = ns || null; return e; }
    createTextNode(t) { return new XmlText(String(t), this); }
    createComment(t) { return new XmlComment(String(t), this); }
    createCDATASection(t) { return new XmlText(String(t), this, true); }
    importNode(n, deep) { return n.cloneNode(deep); }
    getElementById(id) { let f = null; this._walk((e) => { if (!f && e.getAttribute('id') === id) f = e; }); return f; }
  }
  const xmlSerialize = (n) => {
    if (n.nodeType === 3) return xmlEscape(n.data);
    if (n.nodeType === 4) return `<![CDATA[${n.data}]]>`;
    if (n.nodeType === 8) return `<!--${n.data}-->`;
    if (n.nodeType === 9) return n.childNodes.map(xmlSerialize).join('');
    const attrs = n.attributes.map((a) => ` ${a.name}="${xmlEscape(a.value, true)}"`).join('');
    return n.childNodes.length ? `<${n.nodeName}${attrs}>${n.childNodes.map(xmlSerialize).join('')}</${n.nodeName}>` : `<${n.nodeName}${attrs}/>`;
  };
  // Not well-formed: a document whose root is <parsererror>, as browsers give.
  const parseXml = (src, type) => {
    const doc = new XmlDocument(type);
    const fail = (why) => {
      const bad = new XmlDocument(type), e = bad.createElementNS('http://www.mozilla.org/newlayout/xml/parsererror.xml', 'parsererror');
      e.appendChild(bad.createTextNode(why)); bad.appendChild(e); return bad;
    };
    const re = /<!--([\s\S]*?)-->|<!\[CDATA\[([\s\S]*?)\]\]>|<\?[\s\S]*?\?>|<!DOCTYPE(?:[^\[>]|\[[\s\S]*?\])*>|<\/([^\s>]+)\s*>|<([^\s/>!?]+)((?:\s+[^\s=/>]+\s*=\s*(?:"[^"]*"|'[^']*'))*)\s*(\/?)>|([^<]+)|(<)/gi;
    let cur = doc, m;
    while ((m = re.exec(src)) !== null) {
      if (m[1] !== undefined) cur.appendChild(new XmlComment(m[1], doc));
      else if (m[2] !== undefined) cur.appendChild(new XmlText(m[2], doc, true));
      else if (m[3] !== undefined) {
        if (cur === doc || cur.nodeName !== m[3]) return fail(`mismatched tag: </${m[3]}>`);
        cur = cur.parentNode;
      } else if (m[4] !== undefined) {
        if (cur === doc && doc.documentElement) return fail('extra content after the document element');
        const e = new XmlElement(m[4], doc);
        for (const a of m[5].matchAll(/([^\s=/>]+)\s*=\s*(?:"([^"]*)"|'([^']*)')/g)) e.setAttribute(a[1], xmlText(a[2] ?? a[3]));
        cur.appendChild(e);
        // namespaces, now that the element is in place
        e.namespaceURI = e.lookupNamespaceURI(e.prefix);
        for (const a of e.attributes) a.namespaceURI = a.name === 'xmlns' || a.prefix === 'xmlns' ? 'http://www.w3.org/2000/xmlns/' : a.prefix ? e.lookupNamespaceURI(a.prefix) : null;
        if (!m[6]) cur = e;
      } else if (m[7] !== undefined) {
        if (cur === doc) { if (m[7].trim()) return fail('text outside the document element'); continue; }
        cur.appendChild(new XmlText(xmlText(m[7]), doc));
      } else if (m[8] !== undefined) return fail('not well-formed');
    }
    if (cur !== doc) return fail(`unclosed tag: <${cur.nodeName}>`);
    if (!doc.documentElement) return fail('no root element');
    return doc;
  };
  W('XMLDocument', XmlDocument);
  // --- IndexedDB: in memory, for this page's life (as a private window keeps it) -----------------
  // Requests answer as tasks, in order per transaction; a transaction completes once its requests,
  // and those their callbacks made, have answered.
  {
    const keyType = (k) => (typeof k === 'number' && !Number.isNaN(k) ? 1 : k instanceof Date && !isNaN(k) ? 2 : typeof k === 'string' ? 3
      : k instanceof ArrayBuffer || ArrayBuffer.isView(k) ? 4 : Array.isArray(k) ? 5 : 0);
    const cmp = (a, b) => {
      const ta = keyType(a), tb = keyType(b);
      if (!ta || !tb) throw new DOMException('The parameter is not a valid key.', 'DataError');
      if (ta !== tb) return ta < tb ? -1 : 1;
      if (ta === 2) { a = +a; b = +b; }
      if (ta === 4) { a = new Uint8Array(a.buffer || a); b = new Uint8Array(b.buffer || b); for (let i = 0; i < Math.min(a.length, b.length); i++) if (a[i] !== b[i]) return a[i] < b[i] ? -1 : 1; return a.length === b.length ? 0 : a.length < b.length ? -1 : 1; }
      if (ta === 5) { for (let i = 0; i < Math.min(a.length, b.length); i++) { const c = cmp(a[i], b[i]); if (c) return c; } return a.length === b.length ? 0 : a.length < b.length ? -1 : 1; }
      return a === b ? 0 : a < b ? -1 : 1;
    };
    const valid = (k) => { try { cmp(k, k); return true; } catch (e) { return false; } };
    class IDBKeyRange {
      constructor(lower, upper, lowerOpen, upperOpen) { Object.assign(this, { lower, upper, lowerOpen: !!lowerOpen, upperOpen: !!upperOpen }); }
      static only(k) { return new IDBKeyRange(k, k, false, false); }
      static lowerBound(k, open) { return new IDBKeyRange(k, undefined, open, true); }
      static upperBound(k, open) { return new IDBKeyRange(undefined, k, true, open); }
      static bound(l, u, lo, uo) { if (cmp(l, u) > 0) throw new DOMException('lower is greater than upper', 'DataError'); return new IDBKeyRange(l, u, lo, uo); }
      includes(k) {
        if (this.lower !== undefined) { const c = cmp(k, this.lower); if (c < 0 || (c === 0 && this.lowerOpen)) return false; }
        if (this.upper !== undefined) { const c = cmp(k, this.upper); if (c > 0 || (c === 0 && this.upperOpen)) return false; }
        return true;
      }
    }
    const rangeOf = (q) => (q === undefined || q === null ? null : q instanceof IDBKeyRange ? q : IDBKeyRange.only(q));
    const pathValue = (v, path) => {
      if (Array.isArray(path)) return path.map((p) => pathValue(v, p));
      let x = v; for (const part of String(path).split('.')) { if (part === '') continue; if (x === null || typeof x !== 'object' || !(part in x)) return undefined; x = x[part]; }
      return x;
    };
    const setPath = (v, path, k) => { const parts = String(path).split('.'); let x = v; for (const p of parts.slice(0, -1)) x = x[p] ?? (x[p] = {}); x[parts[parts.length - 1]] = k; };
    const names = (arr) => { const l = arrOf(arr.slice().sort()); value(l, 'contains', (n) => l.includes(n)); return l; };
    const dbs = new Map();  // name -> { version, stores: Map(name -> {keyPath, autoIncrement, next, records: [[key, value]], indexes: Map}) }

    class IDBRequest extends EventTarget {
      constructor(source, tx) { super(); this.source = source; this.transaction = tx; this.readyState = 'pending'; this._result = undefined; this.error = null; this.onsuccess = null; this.onerror = null; }
      get result() { return this._result; }
    }
    class IDBOpenDBRequest extends IDBRequest { constructor() { super(null, null); this.onupgradeneeded = null; this.onblocked = null; } }
    class IDBVersionChangeEvent extends Event { constructor(type, init = {}) { super(type, init); Object.assign(of(this), { oldVersion: init.oldVersion ?? 0, newVersion: init.newVersion ?? null }); } }
    eventFields(IDBVersionChangeEvent, ['oldVersion', 'newVersion']);
    const answer = (req, fn, tx) => {
      const run = () => {
        if (tx && tx._done) return;
        try { req._result = fn(); req.readyState = 'done'; dispatch(req, new Event('success')); }
        catch (e) {
          req.readyState = 'done'; req.error = e instanceof DOMException ? e : new DOMException(String(e && e.message || e), 'UnknownError');
          const ev = new Event('error', { bubbles: true, cancelable: true });
          dispatch(req, ev);
          if (tx && !ev.defaultPrevented) tx.abort(req.error);
        }
        if (tx) tx._settle();
      };
      if (tx) tx._queue.push(run); else native.post(run);
      if (tx) tx._kick();
      return req;
    };

    class IDBTransaction extends EventTarget {
      constructor(db, stores, mode) {
        super(); this.db = db; this.mode = mode; this.objectStoreNames = names(stores); this.error = null;
        this.oncomplete = null; this.onerror = null; this.onabort = null; this._queue = []; this._busy = false; this._done = false;
        native.post(() => this._settle());  // one with no requests completes too
      }
      objectStore(n) {
        if (!this.objectStoreNames.contains(n)) throw new DOMException(`No objectStore named ${n} in this transaction`, 'NotFoundError');
        return new IDBObjectStore(this, n);
      }
      _kick() {
        if (this._busy || this._done) return;
        this._busy = true;
        native.post(() => { this._busy = false; const next = this._queue.shift(); if (next) next(); if (this._queue.length) this._kick(); });
      }
      _settle() {
        if (this._done || this._busy || this._queue.length) return;
        native.post(() => {
          if (this._done || this._busy || this._queue.length) return;
          this._done = true;
          dispatch(this, new Event('complete'));
        });
      }
      abort(err) {
        if (this._done) return;
        this._done = true; this._queue.length = 0; this.error = err || null;
        if (this._undo) this._undo();
        native.post(() => dispatch(this, new Event('abort')));
      }
      commit() { this._settle(); }
    }
    const store = (tx, n) => { const s = dbs.get(tx.db.name)?.stores.get(n); if (!s) throw new DOMException(`No objectStore named ${n}`, 'NotFoundError'); return s; };
    const findAt = (recs, key) => { let lo = 0, hi = recs.length; while (lo < hi) { const m = (lo + hi) >> 1; if (cmp(recs[m][0], key) < 0) lo = m + 1; else hi = m; } return lo; };
    const inRange = (recs, range) => (range ? recs.filter((r) => range.includes(r[0])) : recs.slice());
    const writable = (tx) => { if (tx.mode === 'readonly') throw new DOMException('The transaction is read-only.', 'ReadOnlyError'); };
    class IDBObjectStore {
      constructor(tx, n) { this.transaction = tx; this.name = n; const s = store(tx, n); this.keyPath = s.keyPath; this.autoIncrement = s.autoIncrement; }
      get indexNames() { return names([...store(this.transaction, this.name).indexes.keys()]); }
      _put(v, key, add) {
        writable(this.transaction);
        const s = store(this.transaction, this.name), tx = this.transaction;
        v = clone(v);
        return answer(new IDBRequest(this, tx), () => {
          let k = s.keyPath != null ? pathValue(v, s.keyPath) : key;
          if (k === undefined && s.autoIncrement) { k = s.next; if (s.keyPath != null) setPath(v, s.keyPath, k); }
          if (!valid(k)) throw new DOMException('No valid key', 'DataError');
          if (typeof k === 'number' && s.autoIncrement && k >= s.next) s.next = Math.floor(k) + 1;
          const i = findAt(s.records, k), there = i < s.records.length && cmp(s.records[i][0], k) === 0;
          if (there && add) throw new DOMException('Key already exists in the object store.', 'ConstraintError');
          for (const [, ix] of s.indexes) {
            if (!ix.unique) continue;
            const ik = pathValue(v, ix.keyPath);
            if (ik !== undefined && s.records.some((r) => cmp(r[0], k) !== 0 && valid(pathValue(r[1], ix.keyPath)) && cmp(pathValue(r[1], ix.keyPath), ik) === 0))
              throw new DOMException('Unique index constraint failed', 'ConstraintError');
          }
          if (there) s.records[i][1] = v; else s.records.splice(i, 0, [k, v]);
          return k;
        }, tx);
      }
      put(v, k) { return this._put(v, k, false); }
      add(v, k) { return this._put(v, k, true); }
      get(q) { const s = store(this.transaction, this.name), r = rangeOf(q); return answer(new IDBRequest(this, this.transaction), () => { const f = s.records.find((x) => r.includes(x[0])); return f ? clone(f[1]) : undefined; }, this.transaction); }
      getKey(q) { const s = store(this.transaction, this.name), r = rangeOf(q); return answer(new IDBRequest(this, this.transaction), () => s.records.find((x) => r.includes(x[0]))?.[0], this.transaction); }
      getAll(q, n) { const s = store(this.transaction, this.name); return answer(new IDBRequest(this, this.transaction), () => inRange(s.records, rangeOf(q)).slice(0, n || undefined).map((x) => clone(x[1])), this.transaction); }
      getAllKeys(q, n) { const s = store(this.transaction, this.name); return answer(new IDBRequest(this, this.transaction), () => inRange(s.records, rangeOf(q)).slice(0, n || undefined).map((x) => x[0]), this.transaction); }
      count(q) { const s = store(this.transaction, this.name); return answer(new IDBRequest(this, this.transaction), () => inRange(s.records, rangeOf(q)).length, this.transaction); }
      delete(q) {
        writable(this.transaction);
        const s = store(this.transaction, this.name), r = rangeOf(q);
        return answer(new IDBRequest(this, this.transaction), () => { s.records = s.records.filter((x) => !r.includes(x[0])); return undefined; }, this.transaction);
      }
      clear() { writable(this.transaction); const s = store(this.transaction, this.name); return answer(new IDBRequest(this, this.transaction), () => { s.records = []; return undefined; }, this.transaction); }
      openCursor(q, dir) { return openCursor(this, store(this.transaction, this.name).records, rangeOf(q), dir, true, null); }
      openKeyCursor(q, dir) { return openCursor(this, store(this.transaction, this.name).records, rangeOf(q), dir, false, null); }
      createIndex(n, keyPath, o = {}) {
        if (this.transaction.mode !== 'versionchange') throw new DOMException('Not in a version change', 'InvalidStateError');
        store(this.transaction, this.name).indexes.set(n, { keyPath, unique: !!o.unique, multiEntry: !!o.multiEntry });
        return this.index(n);
      }
      deleteIndex(n) { store(this.transaction, this.name).indexes.delete(n); }
      index(n) { if (!store(this.transaction, this.name).indexes.has(n)) throw new DOMException(`No index named ${n}`, 'NotFoundError'); return new IDBIndex(this, n); }
    }
    class IDBIndex {
      constructor(os, n) { this.objectStore = os; this.name = n; const ix = store(os.transaction, os.name).indexes.get(n); Object.assign(this, { keyPath: ix.keyPath, unique: ix.unique, multiEntry: ix.multiEntry }); }
      _entries() {  // [indexKey, primaryKey, value], sorted by index key then primary key
        const s = store(this.objectStore.transaction, this.objectStore.name), out = [];
        for (const [pk, v] of s.records) {
          const k = pathValue(v, this.keyPath);
          for (const ik of this.multiEntry && Array.isArray(k) ? k : [k]) if (valid(ik)) out.push([ik, pk, v]);
        }
        return out.sort((a, b) => cmp(a[0], b[0]) || cmp(a[1], b[1]));
      }
      _req(fn) { return answer(new IDBRequest(this, this.objectStore.transaction), fn, this.objectStore.transaction); }
      get(q) { const r = rangeOf(q); return this._req(() => { const f = this._entries().find((e) => r.includes(e[0])); return f ? clone(f[2]) : undefined; }); }
      getKey(q) { const r = rangeOf(q); return this._req(() => this._entries().find((e) => r.includes(e[0]))?.[1]); }
      getAll(q, n) { const r = rangeOf(q); return this._req(() => this._entries().filter((e) => !r || r.includes(e[0])).slice(0, n || undefined).map((e) => clone(e[2]))); }
      getAllKeys(q, n) { const r = rangeOf(q); return this._req(() => this._entries().filter((e) => !r || r.includes(e[0])).slice(0, n || undefined).map((e) => e[1])); }
      count(q) { const r = rangeOf(q); return this._req(() => this._entries().filter((e) => !r || r.includes(e[0])).length); }
      openCursor(q, dir) { return openCursor(this, null, rangeOf(q), dir, true, this); }
      openKeyCursor(q, dir) { return openCursor(this, null, rangeOf(q), dir, false, this); }
    }
    class IDBCursor {
      get source() { return this._source; }
      continue(key) { this._step(1, key); }
      advance(n) { this._step(n); }
      _step(n, key) {
        if (!this._live) throw new DOMException('The cursor is not waiting', 'InvalidStateError');
        this._live = false;
        answer(this._req, () => {
          let i = this._i + n;
          if (key !== undefined) while (i < this._list.length && cmp(this._list[i][0], key) * this._sign < 0) i++;
          return this._at(i);
        }, this._tx);
      }
      _at(i) {
        this._i = i;
        if (i >= this._list.length) return null;
        const e = this._list[i];
        this.key = e[0]; this.primaryKey = e[1]; this._live = true;
        if (this._values) this.value = clone(e[2]);
        return this;
      }
      update(v) { writable(this._tx); return (this._index ? this._index.objectStore : this._source).put(v, this._store.keyPath == null ? this.primaryKey : undefined); }
      delete() { writable(this._tx); return (this._index ? this._index.objectStore : this._source).delete(this.primaryKey); }
    }
    class IDBCursorWithValue extends IDBCursor {}
    const openCursor = (source, records, range, dir = 'next', values, index) => {
      const os = index ? index.objectStore : source, tx = os.transaction;
      const c = Object.create((values ? IDBCursorWithValue : IDBCursor).prototype);
      c._source = source; c._index = index; c._tx = tx; c._values = values; c._store = store(tx, os.name); c.direction = dir;
      c._sign = /^prev/.test(dir) ? -1 : 1;
      const req = new IDBRequest(source, tx); c._req = req;
      return answer(req, () => {
        let list = index ? index._entries() : records.map((r) => [r[0], r[0], r[1]]);
        if (range) list = list.filter((e) => range.includes(e[0]));
        if (/unique/.test(dir)) list = list.filter((e, i) => i === 0 || cmp(e[0], list[i - 1][0]) !== 0);
        if (c._sign < 0) list.reverse();
        c._list = list;
        return c._at(0);
      }, tx);
    };

    class IDBDatabase extends EventTarget {
      constructor(name) { super(); this.name = name; this.onversionchange = null; this.onclose = null; this.onabort = null; this.onerror = null; this._closed = false; }
      get version() { return dbs.get(this.name)?.version ?? 0; }
      get objectStoreNames() { return names([...(dbs.get(this.name)?.stores.keys() || [])]); }
      createObjectStore(n, o = {}) {
        const d = dbs.get(this.name);
        if (d.stores.has(n)) throw new DOMException(`Object store ${n} already exists`, 'ConstraintError');
        d.stores.set(n, { keyPath: o.keyPath ?? null, autoIncrement: !!o.autoIncrement, next: 1, records: [], indexes: new Map() });
        if (this._upgrade) this._upgrade.objectStoreNames = names([...d.stores.keys()]);
        return new IDBObjectStore(this._upgrade, n);
      }
      deleteObjectStore(n) { dbs.get(this.name).stores.delete(n); }
      transaction(stores, mode = 'readonly') {
        if (this._closed) throw new DOMException('The database connection is closing.', 'InvalidStateError');
        const list = typeof stores === 'string' ? [stores] : [...stores];
        for (const n of list) if (!dbs.get(this.name)?.stores.has(n)) throw new DOMException(`No objectStore named ${n}`, 'NotFoundError');
        return new IDBTransaction(this, list, mode);
      }
      close() { this._closed = true; }
    }
    const factory = {
      open(name, version) {
        name = String(name);
        if (version !== undefined && !(version >= 1)) throw new TypeError('The version must be a positive number');
        const req = new IDBOpenDBRequest();
        native.post(() => {
          let d = dbs.get(name);
          const old = d ? d.version : 0, want = version === undefined ? Math.max(old, 1) : Math.floor(version);
          if (want < old) { req.error = new DOMException('The requested version is less than the existing version.', 'VersionError'); req.readyState = 'done'; dispatch(req, new Event('error')); return; }
          if (!d) dbs.set(name, (d = { version: 0, stores: new Map() }));
          const db = new IDBDatabase(name);
          req._result = db;
          if (want > old) {
            const snapshot = new Map([...d.stores].map(([k, v]) => [k, Object.assign({}, v, { records: v.records.slice(), indexes: new Map(v.indexes) })]));
            d.version = want;
            const tx = new IDBTransaction(db, [...d.stores.keys()], 'versionchange');
            tx._undo = () => { d.version = old; d.stores = snapshot; if (!old) dbs.delete(name); };
            db._upgrade = tx; req.transaction = tx;
            req.readyState = 'done';
            dispatch(req, new IDBVersionChangeEvent('upgradeneeded', { oldVersion: old, newVersion: want }));
            tx.addEventListener('complete', () => { db._upgrade = null; req.transaction = null; dispatch(req, new Event('success')); });
            tx.addEventListener('abort', () => { req._result = undefined; req.error = tx.error || new DOMException('The upgrade was aborted', 'AbortError'); dispatch(req, new Event('error')); });
            tx._settle();
          } else {
            req.readyState = 'done';
            dispatch(req, new Event('success'));
          }
        });
        return req;
      },
      deleteDatabase(name) {
        const req = new IDBOpenDBRequest();
        native.post(() => { const old = dbs.get(String(name))?.version ?? 0; dbs.delete(String(name)); req.readyState = 'done'; dispatch(req, new IDBVersionChangeEvent('success', { oldVersion: old, newVersion: null })); });
        return req;
      },
      databases: () => Promise.resolve([...dbs].map(([name, d]) => ({ name, version: d.version }))),
      cmp,
    };
    W('indexedDB', factory);
    W('IDBFactory', function IDBFactory() { illegal(); });
    for (const [n, C] of Object.entries({ IDBKeyRange, IDBRequest, IDBOpenDBRequest, IDBVersionChangeEvent, IDBTransaction, IDBObjectStore, IDBIndex, IDBCursor, IDBCursorWithValue, IDBDatabase })) W(n, C);
  }

  W('DOMParser', class DOMParser {
    parseFromString(markup, type) {
      const t = toStr(type).toLowerCase();
      if (/^(text|application)\/([\w.+-]+\+)?xml$/.test(t) && t !== 'application/xhtml+xml') return parseXml(toStr(markup), t);
      return detachedDocument(markup, type);
    }
  });
  W('XMLSerializer', class XMLSerializer {
    serializeToString(n) {
      if (n instanceof XmlNode) return xmlSerialize(n);
      if (n.nodeType === 9) return n.documentElement ? this.serializeToString(n.documentElement) : '';
      if (n.nodeType === 11) return Array.from(n.childNodes, (c) => this.serializeToString(c)).join('');
      if (n.nodeType === 3) return xmlEscape(n.data);
      if (n.nodeType === 8) return `<!--${n.data}-->`;
      const out = n.outerHTML || '';  // its elements' namespace is written on the outermost
      return n.nodeType === 1 && !n.hasAttribute('xmlns') ? out.replace(/^<[^\s/>]+/, (tag) => `${tag} xmlns="${n.namespaceURI}"`) : out;
    }
  });
  // Custom properties that scripts register: @property rules of a sheet before the document's adopted ones.
  const registered = new Map();
  const registerProperty = (d) => {
    if (!d || d.name === undefined || d.inherits === undefined) throw new TypeError("Failed to execute 'registerProperty' on 'CSS': required member is undefined.");
    const name = String(d.name), syntax = d.syntax === undefined ? '*' : String(d.syntax);
    if (!/^--./.test(name)) throw new DOMException('Custom property names must start with \'--\'.', 'SyntaxError');
    if (syntax !== '*' && d.initialValue === undefined) throw new DOMException('An initial value must be provided if the syntax is not \'*\'', 'SyntaxError');
    if (registered.has(name)) throw new DOMException('The name provided has already been registered.', 'InvalidModificationError');
    registered.set(name, `@property ${name}{syntax:${JSON.stringify(syntax)};inherits:${!!d.inherits}${d.initialValue === undefined ? '' : `;initial-value:${d.initialValue}`}}`);
    pushAdopted(document);
  };
  const declared = (name, v) => name.startsWith('--') || (!!v.trim() && (native.takesStyle(name, v) ?? cssProperties.has(name.replace(/^-webkit-(?=mask|box-|flex|align|justify|order|transform)/, ''))));
  const supportsLeaf = (text, fn) => { if (fn) return fn === 'selector' ? (() => { try { document.querySelector(text); return true; } catch (e) { return false; } })() : false; const m = /^([\w-]+)\s*:\s*(.+)$/s.exec(text); return m ? declared(m[1].toLowerCase(), m[2]) : null; };
  W('CSS', { supports: (name, v) => (v === undefined ? (/^\s*[\w-]+\s*:/.test(name) ? supportsLeaf(name.trim(), '') : condition(toStr(name), supportsLeaf)) === true : declared(toStr(name).trim().toLowerCase(), toStr(v))), escape: (s) => String(s).replace(/([^\w-])/g, '\\$1'), registerProperty });
  // MessageChannel: its ports are the engine's, so they can go to other documents and workers.
  const portObjects = new Map();  // number -> MessagePort, of those that take messages
  class MessagePort extends EventTarget {
    constructor() { super(); illegal(); }
    postMessage(message, transfer) {
      const p = pack(message, transfer, this), id = portIds.get(this);
      if (id) native.portPost(id, p.packed);
      handOver(p);
    }
    start() { const id = portIds.get(this); if (id) { portObjects.set(id, this); native.portStart(id); } }
    close() { const id = portIds.get(this); if (id) { native.portClose(id); portObjects.delete(id); portIds.set(this, 0); } }
  }
  handlerFields(MessagePort, ['onmessage', 'onmessageerror'], (port, k) => { if (k === 'onmessage') port.start(); });
  function makePort(id) {
    const p = Object.create(MessagePort.prototype);
    portIds.set(p, id);
    return p;
  }
  class MessageChannel {
    #ports;
    constructor() { const id = native.portNew(); this.#ports = [makePort(id), makePort(id + 1)]; }
    get port1() { return this.#ports[0]; }
    get port2() { return this.#ports[1]; }
  }
  // BroadcastChannel: to those of the same name in the documents and workers of this origin.
  const channels = new Map();  // number -> BroadcastChannel
  let nextChannel = 1;
  class BroadcastChannel extends EventTarget {
    #id; #name;
    constructor(name) { need(arguments, 1, 'BroadcastChannel'); super(); this.#name = toStr(name); this.#id = nextChannel++; channels.set(this.#id, this); }
    get name() { return this.#name; }
    postMessage(message) {
      if (!channels.has(this.#id)) throw new DOMException("Failed to execute 'postMessage' on 'BroadcastChannel': Channel is closed", 'InvalidStateError');
      native.broadcast(this.#name, pack(message).packed, this.#id);
    }
    close() { channels.delete(this.#id); }
  }
  handlerFields(BroadcastChannel, ['onmessage', 'onmessageerror']);
  W('MessagePort', MessagePort); W('MessageChannel', MessageChannel); W('BroadcastChannel', BroadcastChannel);

  // MediaSource played by the host (MediaHost::mse_*): the engine splits what is appended into segments
  // and keeps their times (buffered); the host demuxes and plays them.
  function installMse() {
    const bad = (name, msg) => new DOMException(msg || name, name);
    class MseSourceBuffer extends EventTarget {
      constructor(type, source, index) {
        super();
        this._type = type; this._source = source; this._index = index; this._queue = 0;
        this._mode = 'segments'; this.updating = false; this._offset = 0;
        this.appendWindowStart = 0; this.appendWindowEnd = Infinity;
        this.audioTracks = []; this.videoTracks = []; this.textTracks = [];
        for (const h of ['onupdatestart', 'onupdate', 'onupdateend', 'onerror', 'onabort']) this[h] = null;
      }
      get mode() { return this._mode; }
      set mode(v) { this._mode = v === 'sequence' ? 'sequence' : 'segments'; }
      // Moving the timeline (not done: segments keep their own times).
      get timestampOffset() { return this._offset; }
      set timestampOffset(v) { if (this.updating) throw bad('InvalidStateError'); this._offset = +v || 0; }
      get buffered() {
        const el = this._source._media;
        if (!el || this._source._removed(this)) return timeRangesOf([]);
        return timeRangesOf(native.mseBuffered(el, this._index));
      }
      _check() {
        if (this._source._removed(this)) throw bad('InvalidStateError', 'This SourceBuffer has been removed from the parent media source.');
        if (this.updating) throw bad('InvalidStateError', 'This SourceBuffer is still processing an operation.');
      }
      // The operation runs at once; its events follow as a task, as in a browser.
      _finish(error) {
        const serial = ++this._queue;
        this.updating = true;
        native.post(() => {
          if (serial !== this._queue) return;  // aborted
          dispatch(this, new Event('updatestart'));
          this.updating = false;
          if (error) {
            dispatch(this, new Event('error'));
          } else {
            dispatch(this, new Event('update'));
          }
          dispatch(this, new Event('updateend'));
          if (error) this._source.endOfStream('decode');
        });
      }
      appendBuffer(data) {
        this._check();
        const ms = this._source;
        if (ms.readyState === 'ended') { ms._setState('open'); native.mseEnd(ms._media, false); }
        const r = native.mseAppend(ms._media, this._index, data, this._offset);
        if (r === 'quota') throw bad('QuotaExceededError', 'The SourceBuffer is full, and cannot free space to append additional buffers.');
        if (r) console.warn('MediaSource: ' + r);
        this._finish(!!r);
      }
      appendBufferAsync(data) { return new Promise((res, rej) => { try { this.appendBuffer(data); this.addEventListener('updateend', () => res(), { once: true }); } catch (e) { rej(e); } }); }
      remove(start, end) {
        this._check();
        start = +start; end = +end;
        if (!(start >= 0) || !(end > start)) throw new TypeError('Failed to remove: invalid range');
        native.mseRemove(this._source._media, this._index, start, end);
        this._finish(false);
      }
      abort() {
        if (this._source._removed(this)) throw bad('InvalidStateError');
        if (this.updating) {
          this._queue++;
          this.updating = false;
          native.post(() => { dispatch(this, new Event('abort')); dispatch(this, new Event('updateend')); });
        }
        native.mseAbort(this._source._media, this._index);
      }
      changeType(t) { this._check(); this._type = toStr(t); }
    }
    class MseMediaSource extends EventTarget {
      constructor() {
        super();
        this.readyState = 'closed'; this._duration = NaN; this._all = [];
        this.sourceBuffers = arrOf([]); this.activeSourceBuffers = this.sourceBuffers;
        for (const h of ['onsourceopen', 'onsourceended', 'onsourceclose']) this[h] = null;
      }
      static isTypeSupported(t) { return typeof t === 'string' && t !== '' && native.mseSupported(t); }
      static get canConstructInDedicatedWorker() { return false; }
      get handle() { return this; }
      get duration() { return this._duration; }
      set duration(v) {
        v = +v;
        if (!(v >= 0)) throw new TypeError('Failed to set the duration: invalid value');
        if (this.readyState !== 'open') throw bad('InvalidStateError');
        this._duration = v;
        if (this._media) native.mseDuration(this._media, v);
        if (this._media) native.post(() => dispatch(this._media, new Event('durationchange')));
      }
      _removed(sb) { return !this.sourceBuffers.includes(sb); }
      _setState(s) {
        this.readyState = s;
        const type = s === 'open' ? 'sourceopen' : s === 'ended' ? 'sourceended' : 'sourceclose';
        native.post(() => dispatch(this, new Event(type)));
      }
      _attach(el) {
        if (this._media) return;
        this._media = el;
        el._mse = this;
        if (!native.mseOpen(el)) return;
        this._setState('open');
      }
      addSourceBuffer(type) {
        type = toStr(type);
        if (type === '') throw new TypeError('Failed to add a SourceBuffer: the type is empty');
        if (!MseMediaSource.isTypeSupported(type)) throw bad('NotSupportedError', 'The type provided (\'' + type + '\') is unsupported.');
        if (this.readyState !== 'open') throw bad('InvalidStateError');
        const sb = new MseSourceBuffer(type, this, native.mseAdd(this._media, type));
        this.sourceBuffers.push(sb);
        return sb;
      }
      removeSourceBuffer(sb) {
        const i = this.sourceBuffers.indexOf(sb);
        if (i < 0) throw bad('NotFoundError');
        if (sb.updating) sb.abort();
        this.sourceBuffers.splice(i, 1);
      }
      endOfStream(error) {
        if (this.readyState !== 'open') throw bad('InvalidStateError');
        if (this.sourceBuffers.some((b) => b.updating)) throw bad('InvalidStateError');
        this._setState('ended');
        if (!error) {
          // The duration becomes the end of what is buffered.
          let end = 0;
          for (const b of this.sourceBuffers) { const r = b.buffered; if (r.length) end = Math.max(end, r.end(r.length - 1)); }
          if (end > 0 && !(this._duration >= end)) { this._duration = end; native.mseDuration(this._media, end); }
        }
        native.mseEnd(this._media, true);
      }
      setLiveSeekableRange() {}
      clearLiveSeekableRange() {}
    }
    W('MediaSource', MseMediaSource); W('WebKitMediaSource', MseMediaSource); W('SourceBuffer', MseSourceBuffer);
    W('SourceBufferList', Array);
    MediaSource = MseMediaSource;  // the element's src setter tests instanceof
  }

  // MediaSource: players such as hls.js and dash.js require it. Data appended is accepted and dropped;
  // what matters here is that the player goes on to request its playlist and segments.
  const emptyRanges = () => timeRangesOf([]);
  class SourceBuffer extends EventTarget {
    constructor(type, source) {
      super();
      this._type = type; this._source = source; this.mode = 'segments'; this.updating = false; this.timestampOffset = 0;
      this.appendWindowStart = 0; this.appendWindowEnd = Infinity;
      for (const h of ['onupdatestart', 'onupdate', 'onupdateend', 'onerror', 'onabort']) this[h] = null;
    }
    get buffered() { return emptyRanges(); }
    _op() {
      if (this.updating) throw new DOMException('InvalidStateError', 'InvalidStateError');
      this.updating = true;
      native.post(() => {
        dispatch(this, new Event('updatestart'));
        this.updating = false;
        dispatch(this, new Event('update'));
        dispatch(this, new Event('updateend'));
      });
    }
    appendBuffer() { this._op(); }
    remove() { this._op(); }
    abort() { this.updating = false; }
    changeType(t) { this._type = t; }
  }
  class MediaSource extends EventTarget {
    constructor() {
      super();
      this.readyState = 'closed'; this.duration = NaN; this.sourceBuffers = arrOf([]); this.activeSourceBuffers = this.sourceBuffers;
      for (const h of ['onsourceopen', 'onsourceended', 'onsourceclose']) this[h] = null;
    }
    static isTypeSupported(t) { return /^(video|audio)\/(mp4|mp2t|webm|aac|mpeg)/i.test(String(t)); }
    get handle() { return this; }
    _attach(el) {
      this._media = el;
      native.post(() => { this.readyState = 'open'; dispatch(this, new Event('sourceopen')); });
    }
    addSourceBuffer(type) {
      if (!MediaSource.isTypeSupported(type)) throw new DOMException('NotSupportedError', 'NotSupportedError');
      const sb = new SourceBuffer(type, this);
      this.sourceBuffers.push(sb);
      return sb;
    }
    removeSourceBuffer(sb) { const i = this.sourceBuffers.indexOf(sb); if (i >= 0) this.sourceBuffers.splice(i, 1); }
    endOfStream() { this.readyState = 'ended'; native.post(() => dispatch(this, new Event('sourceended'))); }
    setLiveSeekableRange() {}
    clearLiveSeekableRange() {}
  }
  if (!native.mediaHost) {
    W('MediaSource', MediaSource); W('WebKitMediaSource', MediaSource); W('SourceBuffer', SourceBuffer);
    W('SourceBufferList', Array);
  } else if (native.mseSupported('video/mp4; codecs="avc1.42E01E"') || native.mseSupported('video/webm; codecs="vp9"')) {
    installMse();
  }
  W('TimeRanges', TimeRanges);

  // --- web components: custom elements, shadow DOM, constructable style sheets ----------------------
  // Shadow roots are document fragments kept by the engine (Frame::shadow_roots); the layout draws them
  // in place of their host's children, with <slot>s filled from the host.
  const shadowOf = new WeakMap();    // host -> shadow root (open or closed)
  const shadowInfo = new WeakMap();  // shadow root -> { host, mode, delegatesFocus }
  value(E, 'attachShadow', function (init) {
    const mode = init && init.mode;
    if (mode !== 'open' && mode !== 'closed') throw new TypeError("Failed to execute 'attachShadow' on 'Element': mode must be 'open' or 'closed'");
    const root = this._attachShadow();
    Object.setPrototypeOf(root, ShadowRoot.prototype);
    shadowOf.set(this, root);
    shadows = true;
    shadowInfo.set(root, { host: this, mode, delegatesFocus: !!init.delegatesFocus, sheets: [] });
    return root;
  });
  define(E, 'shadowRoot', function () { const r = shadowOf.get(this); return r && shadowInfo.get(r).mode === 'open' ? r : null; });
  define(ShadowRoot.prototype, 'host', function () { return shadowInfo.get(this).host; });
  define(ShadowRoot.prototype, 'mode', function () { return shadowInfo.get(this).mode; });
  define(ShadowRoot.prototype, 'delegatesFocus', function () { return shadowInfo.get(this).delegatesFocus; });
  define(ShadowRoot.prototype, 'activeElement', () => null);
  define(ShadowRoot.prototype, 'slotAssignment', () => 'named');
  value(ShadowRoot.prototype, 'getElementById', function (id) { return this.querySelector('#' + CSS.escape(String(id))); });
  value(Node.prototype, 'getRootNode', function (opts) {
    let n = this;
    for (;;) {
      while (n.parentNode) n = n.parentNode;
      const info = shadowInfo.get(n);
      if (!info || !(opts && opts.composed)) return n;
      n = info.host;
    }
  });
  // Slots: the host's children with a matching slot attribute (or none, for the unnamed slot).
  const slotted = new WeakMap();  // a slot -> what was in it when slotchange was last thought of
  const slotHost = (slot) => { const r = slot.getRootNode(); const i = shadowInfo.get(r); return i ? i.host : null; };
  const assigned = (slot) => {
    const host = slotHost(slot);
    if (!host) return [];
    const name = slot.getAttribute('name') || '';
    for (const s of slot.getRootNode().querySelectorAll('slot')) if ((s.getAttribute('name') || '') === name) { if (s === slot) break; return []; }  // the first of a name has them
    return Array.prototype.filter.call(host.childNodes, (n) => (n.nodeType === 1 ? (n.getAttribute('slot') || '') === name : n.nodeType === 3 && name === ''));
  };
  html('HTMLSlotElement', ['slot'], (p) => {
    reflect(p, 'name');
    value(p, 'assignedNodes', function (o) {
      const a = assigned(this);
      if (!(o && o.flatten)) return a;
      return a.length ? a.flatMap((n) => (n.localName === 'slot' ? n.assignedNodes(o) : [n])) : Array.from(this.childNodes);
    });
    value(p, 'assignedElements', function (o) { return this.assignedNodes(o).filter((n) => n.nodeType === 1); });
    value(p, 'assign', function () {});
  });
  for (const P of [E, Text.prototype]) define(P, 'assignedSlot', function () {
    const slot = slotOf(this);
    return slot && shadowInfo.get(treeRoot(slot)).mode === 'open' ? slot : null;
  });

  // Constructable style sheets and adoptedStyleSheets.
  const sheetOwners = new WeakMap();  // sheet -> Set of documents and shadow roots using it
  const adoptedOf = new WeakMap();    // document or shadow root -> its adoptedStyleSheets array
  // document.fonts: the @font-face rules of the style sheets, and those scripts add. A font is loaded by a text that
  // needs it; how many are on their way comes with each layout (hooks.laidOut).
  const addedFonts = new Set();
  const fontRules = () => [...addedFonts].map((f) => f._rule).join('');
  class FontFace {
    constructor(family, source, about = {}) {
      if (arguments.length < 2) throw new TypeError(`Failed to construct 'FontFace': 2 arguments required, but only ${arguments.length} present.`);
      const data = typeof source !== 'string';
      this.family = toStr(family); this.style = 'normal'; this.weight = 'normal'; this.stretch = 'normal'; this.unicodeRange = 'U+0-10FFFF'; this.featureSettings = 'normal'; this.display = 'auto';
      this.variationSettings = 'normal'; this.ascentOverride = this.descentOverride = this.lineGapOverride = 'normal'; this.sizeAdjust = '100%';
      for (const k in about) if (k in this && about[k] !== undefined) this[k] = toStr(about[k]);
      value(this, '_source', data ? `url(data:font/ttf;base64,${bytesToBase64(bytesOf(source))})` : source);
      value(this, '_state', { status: 'unloaded' });
      value(this, 'loaded', new Promise((ok, no) => { this._state.ok = ok; this._state.no = no; }));
      this.loaded.catch(() => {});
      if (data) this.load();
    }
    get status() { return this._state.status; }
    get _rule() {
      const name = this.family.replace(/^(["'])([^]*)\1$/, '$2').replace(/["\\]/g, '\\$&');
      let s = `@font-face{font-family:"${name}";src:${this._source};font-style:${this.style};font-weight:${this.weight};font-display:${this.display}`;
      if (this.unicodeRange !== 'U+0-10FFFF') s += `;unicode-range:${this.unicodeRange}`;
      if (this.sizeAdjust !== '100%') s += `;size-adjust:${this.sizeAdjust}`;
      return s + '}';
    }
    load() {
      const s = this._state;
      if (s.status !== 'unloaded') return this.loaded;
      s.status = 'loading';
      const url = /url\(\s*(["']?)([^]*?)\1\s*\)/.exec(this._source);
      const done = () => { s.status = 'loaded'; s.ok(this); }, fail = () => { s.status = 'error'; s.no(new DOMException('A network error occurred.', 'NetworkError')); };
      if (!url || url[2].startsWith('data:')) Promise.resolve().then(url || /local\(/.test(this._source) ? done : fail);
      else G.fetch(url[2]).then((r) => (r.ok ? r.arrayBuffer().then(done) : fail()), fail);
      return this.loaded;
    }
  }
  const bytesToBase64 = (b) => { let s = ''; for (let i = 0; i < b.length; i += 8192) s += String.fromCharCode(...b.subarray(i, i + 8192)); return native.btoa(s); };
  eventClass('FontFaceSetLoadEvent', Event, { fontfaces: [] });
  const fontWaits = [], fontsTold = new Set();
  let fontsComing = 0, fontsReady, fontsSettled = false, settleFonts, fontCanvas;
  const waitForFonts = () => { fontsSettled = false; fontsReady = new Promise((ok) => { settleFonts = () => { fontsSettled = true; ok(document.fonts); }; }); };
  waitForFonts();
  const sheetFonts = () => {  // as FontFaces, which say how far they are
    const all = native.fontFaces() || [], out = [];
    for (let i = 1; i < all.length; i += 4) {
      if ([...addedFonts].some((f) => f.family.replace(/["']/g, '') === all[i])) continue;
      const f = new FontFace(all[i], 'local("")', { weight: all[i + 1], style: all[i + 2] });
      f._state.status = all[i + 3];
      if (all[i + 3] === 'loaded') f._state.ok(f);
      out.push(f);
    }
    return out;
  };
  const fontNames = (font) => {
    if (!fontCanvas) fontCanvas = document.createElement('canvas').getContext('2d');
    fontCanvas.font = '10px a'; fontCanvas.font = font;
    const m = /px(?:\/\S+)?\s+([^]+)$/.exec(fontCanvas.font);
    if (fontCanvas.font === '10px a' && !/^\s*10px\s+a\s*$/.test(font)) throw new DOMException(`Could not resolve '${font}' as a font.`, 'SyntaxError');
    return (m ? m[1] : '').split(',').map((n) => n.trim().replace(/^["']|["']$/g, '').toLowerCase());
  };
  class FontFaceSet extends EventTarget {
    get status() { return fontsComing > 0 ? 'loading' : 'loaded'; }
    get ready() {
      if (!fontsSettled && fontsComing === 0 && readyState !== 'loading') {
        const all = native.fontFaces();
        if (!all || +all[0] === 0) settleFonts();
      }
      if (!fontsSettled) native.setTimer(() => { if (!fontsSettled) settleFonts(); }, 5000, false, []);
      return fontsReady;
    }
    get size() { return this._all().length; }
    _all() { return [...sheetFonts(), ...addedFonts]; }
    add(f) { if (!(f instanceof FontFace)) throw new TypeError("Failed to execute 'add' on 'FontFaceSet': parameter 1 is not of type 'FontFace'."); if (!addedFonts.has(f)) { addedFonts.add(f); pushAdopted(document); } return this; }
    delete(f) { const had = addedFonts.delete(f); if (had) pushAdopted(document); return had; }
    clear() { addedFonts.clear(); pushAdopted(document); }
    has(f) { return addedFonts.has(f); }
    forEach(fn, self) { for (const f of this._all()) fn.call(self, f, f, this); }
    values() { return this._all().values(); }
    keys() { return this._all().values(); }
    entries() { return this._all().map((f) => [f, f]).values(); }
    [Symbol.iterator]() { return this.values(); }
    check(font, text = ' ') { const names = fontNames(toStr(font)); return this._all().every((f) => !names.includes(f.family.replace(/["']/g, '').toLowerCase()) || f.status === 'loaded'); }
    load(font, text = ' ') {
      let names;
      try { names = fontNames(toStr(font)); } catch (e) { return Promise.reject(e); }
      const mine = () => this._all().filter((f) => names.includes(f.family.replace(/["']/g, '').toLowerCase()));
      const asked = mine();
      if (!asked.length) return Promise.resolve([]);
      fontCanvas.measureText(toStr(text) || ' ');  // (a text needs it)
      const all = native.fontFaces();
      if (!all || +all[0] === 0) return Promise.resolve(mine().filter((f) => f.status === 'loaded'));
      fontsNow(+all[0]);
      return new Promise((ok) => fontWaits.push(() => ok(mine().filter((f) => f.status === 'loaded'))));
    }
  }
  for (const type of ['loading', 'loadingdone', 'loadingerror']) FontFaceSet.prototype['on' + type] = null;
  W('FontFace', FontFace); W('FontFaceSet', FontFaceSet);
  const documentFonts = Object.create(FontFaceSet.prototype);
  define(D, 'fonts', () => documentFonts);
  const fontsNow = (n) => {
    const before = fontsComing;
    fontsComing = n;
    if (n > 0 && before === 0) {
      if (fontsSettled) waitForFonts();
      dispatch(documentFonts, new G.FontFaceSetLoadEvent('loading'));
    } else if (n === 0 && before > 0) {
      // (those that came since it was last told)
      const all = sheetFonts().filter((f) => { const k = f.family + '|' + f.weight + '|' + f.style + '|' + f.status; return f.status !== 'unloaded' && !fontsTold.has(k) && fontsTold.add(k); });
      const bad = all.filter((f) => f.status === 'error'), good = all.filter((f) => f.status === 'loaded');
      for (const done of fontWaits.splice(0)) done();
      native.post(() => {
        if (good.length) dispatch(documentFonts, new G.FontFaceSetLoadEvent('loadingdone', { fontfaces: good }));
        if (bad.length) dispatch(documentFonts, new G.FontFaceSetLoadEvent('loadingerror', { fontfaces: bad }));
        if (fontsComing === 0 && !fontsSettled) settleFonts();
      });
      return;
    }
    if (n === 0 && !fontsSettled && readyState !== 'loading') settleFonts();
  };
  const pushAdopted = (owner) => {
    owner._setAdoptedCss((owner === document ? [...registered.values()].join('') + fontRules() : '') + (adoptedOf.get(owner) || []).filter((s) => !s.disabled).map((s) => s._text).join('\n'));
  };
  // A sheet's text as the texts of its rules. Braces and semicolons inside strings, comments and url()
  // are not the sheet's own.
  const splitRules = (text) => {
    const rules = [], token = /"(?:[^"\\\n]|\\[^])*"|'(?:[^'\\\n]|\\[^])*'|\/\*[^]*?\*\/|\burl\([^"')]*\)|[{};]/g;
    let depth = 0, start = 0;
    const end = (i) => { const r = text.slice(start, i).trim(); if (r && r !== ';' && !/^@charset\b/i.test(r)) rules.push(r); start = i; };
    for (let m; (m = token.exec(text)) !== null;) {
      const t = m[0];
      if (t === '{') depth++;
      else if (t === '}') { if (depth > 0 && --depth === 0) end(token.lastIndex); }
      else if (t === ';') { if (depth === 0) end(token.lastIndex); }
      else if (depth === 0 && t[0] === '/' && !text.slice(start, m.index).trim()) start = token.lastIndex;
    }
    return rules;
  };
  // CSSOM rules. A sheet's rules are read from its text once and kept; editing them writes the text
  // again, and text written by anyone else (a <style>'s textContent) is read again when next asked for.
  const GROUPS = { media: 4, supports: 12, container: 0, layer: 0, document: 13, scope: 0 };
  const sheetRules = new WeakMap();  // sheet -> { text, list }
  const rulesOf = (sheet) => {
    const text = sheet._text;
    let s = sheetRules.get(sheet);
    if (!s || s.text !== text) sheetRules.set(sheet, s = { text, list: arrOf(splitRules(text).map((t) => ruleOf(sheet, t, null))) });
    return s.list;
  };
  const textOf = (list) => list.map((r) => r.cssText).join('\n');
  const written = (sheet) => {
    const s = sheetRules.get(sheet);
    if (!s) return;
    s.text = textOf(s.list);
    sheet.replaceSync(s.text);
  };
  const insertIn = (sheet, parent, list, rule, index) => {
    index = index === undefined ? 0 : Number(index);
    if (!(index >= 0 && index <= list.length)) throw new DOMException('The index is out of range.', 'IndexSizeError');
    list.splice(index, 0, ...splitRules(toStr(rule)).map((t) => ruleOf(sheet, t, parent)));
    written(sheet);
    return index;
  };
  const deleteIn = (sheet, list, index) => {
    index = Number(index);
    if (!(index >= 0 && index < list.length)) throw new DOMException('The index is out of range.', 'IndexSizeError');
    list.splice(index, 1);
    written(sheet);
  };
  // A rule's declarations; told of a change, the sheet is written again.
  const ruleStyle = (rule, body, changed) => {
    const all = new Map();  // name -> [value, 'important' or '']
    const parse = (css) => {
      all.clear();
      for (const m of css.replace(/\/\*[\s\S]*?\*\//g, '').matchAll(/([-\w]+)\s*:((?:[^;"'()]|"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*'|\((?:[^()"']|"[^"]*"|'[^']*'|\([^()]*\))*\))*)/g)) {
        const v = m[2].trim(), hard = /\s*!\s*important$/i.exec(v), name = m[1].startsWith('--') ? m[1] : m[1].toLowerCase();
        all.delete(name);
        if (v) all.set(name, hard ? [v.slice(0, hard.index), 'important'] : [v, '']);
      }
    };
    parse(body);
    const text = () => [...all].map(([k, [v, i]]) => `${k}: ${v}${i ? ' !important' : ''};`).join(' ');
    const base = {
      getPropertyValue: (n) => (all.get(String(n)) || [''])[0], getPropertyPriority: (n) => (all.get(String(n)) || ['', ''])[1], item: (i) => [...all.keys()][i] || '',
      setProperty(n, v, i = '') { v = toStr(v).trim(); if (!v) { base.removeProperty(n); return; } all.set(String(n), [v, i ? 'important' : '']); changed(text()); },
      removeProperty(n) { const old = base.getPropertyValue(n); if (all.delete(String(n))) changed(text()); return old; },
    };
    const style = new Proxy(Object.create(CSSStyleDeclaration.prototype), {
      get(o, k) {
        if (typeof k !== 'string') return k === Symbol.iterator ? () => all.keys() : o[k];
        if (base[k]) return base[k];
        if (k === 'cssText') return text();
        if (k === 'length') return all.size;
        if (k === 'parentRule') return rule;
        if (/^\d+$/.test(k)) return [...all.keys()][k];
        return base.getPropertyValue(k === 'cssFloat' ? 'float' : cssName(k));
      },
      set(o, k, v) { if (k === 'cssText') { parse(toStr(v)); changed(text()); } else base.setProperty(k === 'cssFloat' ? 'float' : cssName(String(k)), v); return true; },
      has: (o, k) => k in o || k in base || knowsStyle(k),
    });
    define(rule, 'style', () => style, (v) => { style.cssText = v; });
  };
  class CSSRule { constructor() { illegal(); } }
  ['STYLE', 'CHARSET', 'IMPORT', 'MEDIA', 'FONT_FACE', 'PAGE', 'KEYFRAMES', 'KEYFRAME', '', 'NAMESPACE', 'COUNTER_STYLE', 'SUPPORTS'].forEach((k, i) => {
    if (k) for (const o of [CSSRule, CSSRule.prototype]) Object.defineProperty(o, k + '_RULE', { value: i + 1, enumerable: true });
  });
  class CSSGroupingRule extends CSSRule {}
  class CSSConditionRule extends CSSGroupingRule {}
  class CSSStyleRule extends CSSRule {}
  class CSSMediaRule extends CSSConditionRule {}
  class CSSSupportsRule extends CSSConditionRule {}
  class CSSContainerRule extends CSSConditionRule {}
  class CSSLayerBlockRule extends CSSGroupingRule {}
  class CSSKeyframesRule extends CSSRule {}
  class CSSFontFaceRule extends CSSRule {}
  class CSSPageRule extends CSSRule {}
  class CSSImportRule extends CSSRule {}
  class CSSPropertyRule extends CSSRule {}
  const ruleKinds = { media: CSSMediaRule, supports: CSSSupportsRule, container: CSSContainerRule, layer: CSSLayerBlockRule, keyframes: CSSKeyframesRule, 'font-face': CSSFontFaceRule, page: CSSPageRule, import: CSSImportRule, property: CSSPropertyRule };
  for (const C of [CSSRule, CSSGroupingRule, CSSConditionRule, CSSStyleRule, ...Object.values(ruleKinds)]) W(C.name, C);
  const ruleOf = (sheet, cssText, parentRule) => {
    const kind = /^@([\w-]+)/.exec(cssText);
    const r = Object.assign(Object.create((kind ? ruleKinds[kind[1]] || CSSRule : CSSStyleRule).prototype), { cssText, parentStyleSheet: sheet, parentRule });
    const at = /^@([\w-]+)\s*([^{]*)/.exec(cssText);
    if (at && at[1] in GROUPS && cssText.endsWith('}')) {
      const open = cssText.indexOf('{');
      let list = null;  // its own rules, read when first asked for
      const own = () => list || (list = arrOf(splitRules(cssText.slice(open + 1, -1)).map((t) => ruleOf(sheet, t, r))));
      r.type = GROUPS[at[1]];
      r.conditionText = at[2].trim();
      if (at[1] === 'container') {
        const name = /^(?!not\b)[^\s(]+(?=\s|$)/i.exec(r.conditionText);
        r.containerName = name ? name[0] : '';
        r.containerQuery = r.conditionText.slice(r.containerName.length).trim();
      }
      if (at[1] === 'media') r.media = { mediaText: r.conditionText, length: 1, item: () => r.conditionText };
      define(r, 'cssText', () => (list ? `${cssText.slice(0, open + 1)}${textOf(list)}}` : cssText));
      define(r, 'cssRules', own);
      r.insertRule = (rule, index) => insertIn(sheet, r, own(), rule, index);
      r.deleteRule = (index) => deleteIn(sheet, own(), index);
    } else if (at) {
      r.type = at[1] === 'keyframes' ? 7 : at[1] === 'font-face' ? 5 : at[1] === 'page' ? 6 : at[1] === 'import' ? 3 : 0;
      if (r.type === 7) r.name = at[2].trim();
      if (at[1] === 'property') {
        const of = (k) => { const m = new RegExp(`[{;]\\s*${k}\\s*:\\s*("[^"]*"|'[^']*'|[^;}]*)`).exec(cssText); return m ? m[1].trim() : null; };
        r.name = at[2].trim(); r.syntax = (of('syntax') || '').replace(/^["']|["']$/g, ''); r.inherits = of('inherits') === 'true'; r.initialValue = of('initial-value');
      }
    } else {
      const open = cssText.indexOf('{');
      r.type = 1;
      r.selectorText = cssText.slice(0, open).trim();
      const body = cssText.slice(open + 1, cssText.lastIndexOf('}')).trim();
      ruleStyle(r, body, (css) => { cssText = `${r.selectorText} { ${css} }`; if (sheetRules.get(sheet)) written(sheet); });
      define(r, 'cssText', () => cssText);
    }
    return r;
  };
  class CSSStyleSheet {
    constructor(opts = {}) {
      Object.defineProperty(this, '_text', { value: '', writable: true });
      this.disabled = !!opts.disabled;
      this.media = { mediaText: toStr(opts.media), length: 0 };
      this.href = null; this.ownerNode = null; this.ownerRule = null; this.parentStyleSheet = null;
      this.title = null; this.type = 'text/css';
    }
    get cssRules() { return rulesOf(this); }
    get rules() { return this.cssRules; }
    replaceSync(text) { this._text = toStr(text); const o = sheetOwners.get(this); if (o) o.forEach(pushAdopted); }
    replace(text) { try { this.replaceSync(text); return Promise.resolve(this); } catch (e) { return Promise.reject(e); } }
    insertRule(rule, index = 0) { return insertIn(this, null, rulesOf(this), rule, index); }
    deleteRule(index) { deleteIn(this, rulesOf(this), index); }
    addRule(sel, style, index) { return this.insertRule(`${sel} { ${style} }`, index === undefined ? rulesOf(this).length : index); }
    removeRule(i) { this.deleteRule(i || 0); }
  }
  W('CSSStyleSheet', CSSStyleSheet);
  W('StyleSheet', CSSStyleSheet);
  // A <style>'s sheet is its text: rules inserted (CSS-in-JS libraries insert theirs one by one) are
  // written into the element, so they style the page as they do in browsers. One sheet per element.
  const elementSheets = new WeakMap();
  define(byTag.get('style'), 'sheet', function () {
    if (!this.isConnected) return null;
    let sh = elementSheets.get(this);
    if (!sh) {
      sh = Object.create(CSSStyleSheet.prototype);
      const el = this;
      Object.defineProperty(sh, '_text', { get: () => el.textContent, set: (v) => { if (el.textContent !== v) el.textContent = v; } });
      Object.assign(sh, { disabled: false, href: null, ownerNode: el, ownerRule: null, parentStyleSheet: null, title: el.getAttribute('title'), type: 'text/css' });
      sh.media = { mediaText: el.getAttribute('media') || '', length: 0 };
      elementSheets.set(this, sh);
    }
    return sh;
  });
  // A <link>'s: there once it has loaded. What another site's has in it is not told, as in browsers.
  define(byTag.get('link'), 'sheet', function () {
    const rel = toStr(this.getAttribute('rel')).toLowerCase().split(/\s+/);
    if (!this.isConnected || !this.href || !rel.includes('stylesheet') || rel.includes('alternate') || this.hasAttribute('disabled')) return null;
    const href = this.href;
    let sh = elementSheets.get(this);
    if (sh && sh.href === href) return sh;
    if (native.sheetText(href) === null) return null;
    sh = Object.create(CSSStyleSheet.prototype);
    const el = this, open = this.hasAttribute('crossorigin') || new URL(href).origin === G.location.origin;
    Object.defineProperty(sh, '_text', {
      get: () => { if (!open) throw new DOMException("Failed to read the 'cssRules' property from 'CSSStyleSheet': Cannot access rules", 'SecurityError'); return native.sheetText(href) || ''; },
      set: (v) => { native.sheetText(href, v); },
    });
    Object.assign(sh, { href, ownerNode: el, ownerRule: null, parentStyleSheet: null, title: el.getAttribute('title'), type: 'text/css' });
    Object.defineProperty(sh, 'disabled', { get: () => el.hasAttribute('disabled'), set: (v) => { el.toggleAttribute('disabled', !!v); } });
    sh.media = { mediaText: el.getAttribute('media') || '', length: 0 };
    elementSheets.set(this, sh);
    return sh;
  });
  define(byTag.get('link'), 'disabled', function () { return this.hasAttribute('disabled'); }, function (v) { this.toggleAttribute('disabled', !!v); });
  define(Document.prototype, 'styleSheets', function () {
    return listOf([...this.querySelectorAll('style,link[rel~=stylesheet i]')].map((el) => el.sheet).filter(Boolean));
  });
  for (const P of [Document.prototype, ShadowRoot.prototype]) {
    define(P, 'adoptedStyleSheets', function () { return adoptedOf.get(this) || []; }, function (list) {
      const sheets = Array.from(list || []);
      for (const s of sheets) if (!(s instanceof CSSStyleSheet)) throw new TypeError("Failed to set 'adoptedStyleSheets': not a CSSStyleSheet");
      for (const s of adoptedOf.get(this) || []) { const o = sheetOwners.get(s); if (o) o.delete(this); }
      for (const s of sheets) { if (!sheetOwners.has(s)) sheetOwners.set(s, new Set()); sheetOwners.get(s).add(this); }
      adoptedOf.set(this, sheets);
      pushAdopted(this);
    });
  }

  // TreeWalker, NodeIterator and NodeFilter, as the DOM standard has them (templating libraries walk
  // comments to find their markers).
  const NodeFilter = { FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1,
    SHOW_ATTRIBUTE: 0x2, SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8, SHOW_ENTITY_REFERENCE: 0x10, SHOW_ENTITY: 0x20,
    SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80, SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200,
    SHOW_DOCUMENT_FRAGMENT: 0x400, SHOW_NOTATION: 0x800 };
  W('NodeFilter', NodeFilter);
  const filterNode = (w, n) => {
    if (!(w.whatToShow & (1 << (n.nodeType - 1)))) return 3;
    const f = w.filter;
    if (!f) return 1;
    return typeof f === 'function' ? f(n) : f.acceptNode(n);
  };
  class TreeWalker {
    constructor() { illegal(); }
    nextNode() {
      let node = this.currentNode, result = 1;
      for (;;) {
        while (result !== 2 && node.firstChild) {
          node = node.firstChild;
          result = filterNode(this, node);
          if (result === 1) { this.currentNode = node; return node; }
        }
        let temp = node, sibling = null;
        while (temp) {
          if (temp === this.root) return null;
          sibling = temp.nextSibling;
          if (sibling) { node = sibling; break; }
          temp = temp.parentNode;
        }
        if (!temp) return null;
        result = filterNode(this, node);
        if (result === 1) { this.currentNode = node; return node; }
      }
    }
    previousNode() {
      let node = this.currentNode;
      while (node !== this.root) {
        let sibling = node.previousSibling;
        while (sibling) {
          node = sibling;
          let result = filterNode(this, node);
          while (result !== 2 && node.lastChild) { node = node.lastChild; result = filterNode(this, node); }
          if (result === 1) { this.currentNode = node; return node; }
          sibling = node.previousSibling;
        }
        if (node === this.root || !node.parentNode) return null;
        node = node.parentNode;
        if (filterNode(this, node) === 1) { this.currentNode = node; return node; }
      }
      return null;
    }
    parentNode() {
      let node = this.currentNode;
      while (node && node !== this.root) {
        node = node.parentNode;
        if (node && filterNode(this, node) === 1) { this.currentNode = node; return node; }
      }
      return null;
    }
    _child(first) {
      for (let n = first ? this.currentNode.firstChild : this.currentNode.lastChild; n; n = first ? n.nextSibling : n.previousSibling) {
        if (filterNode(this, n) === 1) { this.currentNode = n; return n; }
      }
      return null;
    }
    firstChild() { return this._child(true); }
    lastChild() { return this._child(false); }
    _sibling(next) {
      if (this.currentNode === this.root) return null;
      for (let n = next ? this.currentNode.nextSibling : this.currentNode.previousSibling; n; n = next ? n.nextSibling : n.previousSibling) {
        if (filterNode(this, n) === 1) { this.currentNode = n; return n; }
      }
      return null;
    }
    nextSibling() { return this._sibling(true); }
    previousSibling() { return this._sibling(false); }
  }
  W('TreeWalker', TreeWalker);
  const makeWalker = (P, root, whatToShow, filter) => {
    if (!(root instanceof Node)) throw new TypeError("Failed to execute: parameter 1 is not of type 'Node'.");
    const w = Object.create(P.prototype);
    Object.defineProperties(w, {
      root: { value: root, enumerable: true },
      whatToShow: { value: whatToShow === undefined ? 0xFFFFFFFF : whatToShow >>> 0, enumerable: true },
      filter: { value: filter || null, enumerable: true },
    });
    w.currentNode = root;
    return w;
  };
  value(D, 'createTreeWalker', (root, whatToShow, filter) => makeWalker(TreeWalker, root, whatToShow, filter));
  class NodeIterator {
    constructor() { illegal(); }
    get referenceNode() { return this.currentNode; }
    get pointerBeforeReferenceNode() { return !!this._before; }
    nextNode() {
      let node = this.currentNode;
      for (;;) {
        if (this._before) this._before = false;
        else {
          let next = node.firstChild;
          if (!next) for (let t = node; t && t !== this.root && !(next = t.nextSibling); t = t.parentNode);
          if (!next) return null;
          node = next;
        }
        this.currentNode = node;
        if (filterNode(this, node) === 1) return node;
      }
    }
    previousNode() {
      let node = this.currentNode;
      for (;;) {
        if (!this._before) this._before = true;
        else {
          if (node === this.root) return null;
          let prev = node.previousSibling;
          if (prev) { while (prev.lastChild) prev = prev.lastChild; node = prev; } else node = node.parentNode;
          if (!node) return null;
        }
        this.currentNode = node;
        if (filterNode(this, node) === 1) return node;
      }
    }
    detach() {}
  }
  W('NodeIterator', NodeIterator);
  value(D, 'createNodeIterator', (root, whatToShow, filter) => { const w = makeWalker(NodeIterator, root, whatToShow, filter); value(w, '_before', true); return w; });

  // <template>: one contents fragment per template, kept by the engine.
  // What is in one is asleep: its custom elements are upgraded once they are in the page, or imported into it.
  const asleep = new WeakSet();  // contents, and copies of what is in them
  define(byTag.get('template'), 'content', function () { const c = this._templateContent; if (c) asleep.add(c); return c; });

  // Custom elements. HTMLElement becomes constructible by registered classes: a constructor run to
  // upgrade an element returns that element; any other creates a new one.
  const ce = { defs: new Map(), byCtor: new Map(), state: new WeakMap(), tracked: new Set(), connected: new WeakMap(),
    upgrading: null, waiting: new Map(), syncing: false };
  const rawCreateElement = nodeProto.createElement;
  const NativeHTMLElement = HTMLElement;
  const HTMLElementCtor = function HTMLElement() {
    const def = new.target && ce.byCtor.get(new.target);
    if (!def) throw new TypeError('Illegal constructor');
    let el = ce.upgrading;
    ce.upgrading = null;
    if (!el) {
      el = rawCreateElement.call(document, def.name);
      ce.state.set(el, 'custom');
      ce.tracked.add(el);
    }
    Object.setPrototypeOf(el, new.target.prototype);
    return el;
  };
  HTMLElementCtor.prototype = NativeHTMLElement.prototype;
  value(NativeHTMLElement.prototype, 'constructor', HTMLElementCtor);
  value(G, 'HTMLElement', HTMLElementCtor);
  const ceCall = (el, name, ...args) => {
    const fn = el[name];
    if (typeof fn === 'function') { try { fn.apply(el, args); } catch (e) { reportError(e); } }
  };
  const ceDef = (el) => (ce.state.get(el) === 'custom' ? ce.defs.get(el.localName) : undefined);
  const ceUpgrade = (el) => {
    const def = ce.defs.get(el.localName);
    if (!def || ce.state.has(el)) return;
    ce.state.set(el, 'pending');
    ce.upgrading = el;
    try {
      const r = new def.C();
      if (r !== el) throw new TypeError('A custom element constructor must not return another object');
    } catch (e) {
      ce.upgrading = null;
      ce.state.set(el, 'failed');
      reportError(e);
      return;
    }
    ce.state.set(el, 'custom');
    ce.tracked.add(el);
    for (const a of el.getAttributeNames()) if (def.observed.has(a)) ceCall(el, 'attributeChangedCallback', a, null, el.getAttribute(a));
  };
  // Upgrades the defined elements under root (shadow trees included), in tree order.
  const ceScan = (root) => {
    if (!ce.defs.size || !root) return;
    const visit = (r) => {
      const all = r.nodeType === 1 ? [r, ...r._querySelectorAll('*')] : r._querySelectorAll('*');
      for (const el of all) {
        if (ce.defs.has(el.localName) && !ce.state.has(el)) ceUpgrade(el);
        const sr = shadowOf.get(el);
        if (sr) visit(sr);
      }
    };
    visit(root);
  };
  // connectedCallback / disconnectedCallback for every custom element whose connection changed.
  const ceSync = () => {
    if (ce.syncing || !ce.tracked.size) return;
    ce.syncing = true;
    try {
      let changed = true;
      for (let round = 0; changed && round < 8; round++) {
        changed = false;
        for (const el of ce.tracked) {
          const now = el.isConnected;
          if (now === (ce.connected.get(el) || false)) continue;
          ce.connected.set(el, now);
          changed = true;
          ceCall(el, now ? 'connectedCallback' : 'disconnectedCallback');
        }
      }
    } finally { ce.syncing = false; }
  };
  // After a change below root (or of `added` alone): those in the page now are upgraded, others when they get there.
  const awake = (n) => { while (n.parentNode) n = n.parentNode; return !asleep.has(n); };
  // After markup was parsed into el: its elements are upgraded wherever it is, but for a template's.
  const ceParsed = (el) => { if (ce.defs.size && el) { if (el.localName !== 'template' && awake(el)) ceScan(el); ceSync(); } };
  const ceAfter = (root, added = root) => { if (ce.defs.size) { if (root && root.isConnected) ceScan(added); ceSync(); } };
  for (const m of ['appendChild', 'insertBefore', 'replaceChild']) {
    const raw = nodeProto[m];
    value(nodeProto, m, function (...a) { const r = raw.apply(this, a); ceAfter(this, a[0] && a[0].nodeType === 1 ? a[0] : this); return r; });
  }
  {
    const raw = nodeProto.cloneNode;
    value(nodeProto, 'cloneNode', function (deep) {
      const c = raw.call(this, deep);
      if (!ce.defs.size && !asleep.has(this)) return c;
      if (!awake(this)) asleep.add(c); else if (c.nodeType === 1 || c.nodeType === 11) ceScan(c);
      return c;
    });
    value(D, 'importNode', function (n, deep) {
      const c = raw.call(n, deep);
      if (this === document && (c.nodeType === 1 || c.nodeType === 11)) ceScan(c);
      return c;
    });
  }
  for (const m of ['removeChild', 'remove']) {
    const raw = nodeProto[m];
    value(nodeProto, m, function (...a) { const r = raw.apply(this, a); if (ce.tracked.size) ceSync(); return r; });
  }
  {
    const raw = nodeProto.insertAdjacentHTML;
    value(nodeProto, 'insertAdjacentHTML', function (...a) { const r = raw.apply(this, a); ceParsed(this.parentNode || this); return r; });
  }
  for (const p of ['innerHTML', 'outerHTML', 'textContent']) {
    const d = Object.getOwnPropertyDescriptor(nodeProto, p);
    Object.defineProperty(nodeProto, p, { get: d.get, set(v) { const parent = this.parentNode; d.set.call(this, v); ceParsed(p === 'outerHTML' ? parent : this); }, configurable: true });
  }
  for (const m of ['setAttribute', 'removeAttribute']) {
    const raw = nodeProto[m];
    value(nodeProto, m, function (name, v) {
      const def = ceDef(this);
      if (!def) return raw.call(this, name, v);
      const n = String(name).toLowerCase(), old = this.getAttribute(n);
      const r = raw.call(this, name, v);
      if (def.observed.has(n)) ceCall(this, 'attributeChangedCallback', n, old, this.getAttribute(n));
      return r;
    });
  }
  value(Document.prototype, 'createElement', function (name, opts) {
    const def = this === document && ce.defs.get(String(name).toLowerCase());
    if (def) {
      try { return new def.C(); } catch (e) { reportError(e); }
    }
    const el = rawCreateElement.call(this, name);
    if (opts && typeof opts === 'object' && opts.is) el.setAttribute('is', opts.is);
    return el;
  });
  const validName = (n) => /^[a-z][.0-9_a-z\u00b7\u00c0-\uffff-]*-[.0-9_a-z\u00b7\u00c0-\uffff-]*$/.test(n) &&
    !/^(annotation-xml|color-profile|font-face|font-face-src|font-face-uri|font-face-format|font-face-name|missing-glyph)$/.test(n);
  class CustomElementRegistry {
    define(name, C, options) {
      name = String(name);
      if (typeof C !== 'function') throw new TypeError("Failed to execute 'define' on 'CustomElementRegistry': The provided callback is not a function.");
      if (!validName(name)) throw new DOMException(`Failed to execute 'define' on 'CustomElementRegistry': "${name}" is not a valid custom element name`, 'SyntaxError');
      if (ce.defs.has(name)) throw new DOMException(`Failed to execute 'define' on 'CustomElementRegistry': the name "${name}" has already been used with this registry`, 'NotSupportedError');
      if (ce.byCtor.has(C)) throw new DOMException("Failed to execute 'define' on 'CustomElementRegistry': this constructor has already been used with this registry", 'NotSupportedError');
      if (options && options.extends) return;  // customized built-ins: not supported (nor in Safari)
      const observed = new Set(Array.from(C.observedAttributes || [], String));
      const def = { name, C, observed };
      ce.defs.set(name, def);
      ce.byCtor.set(C, def);
      ceScan(document);
      ceSync();
      const w = ce.waiting.get(name);
      if (w) { ce.waiting.delete(name); w.resolve(C); }
    }
    get(name) { const d = ce.defs.get(String(name)); return d ? d.C : undefined; }
    getName(C) { const d = ce.byCtor.get(C); return d ? d.name : null; }
    whenDefined(name) {
      name = String(name);
      if (!validName(name)) return Promise.reject(new DOMException(`"${name}" is not a valid custom element name`, 'SyntaxError'));
      const d = ce.defs.get(name);
      if (d) return Promise.resolve(d.C);
      if (!ce.waiting.has(name)) { let resolve; const promise = new Promise((r) => { resolve = r; }); ce.waiting.set(name, { promise, resolve }); }
      return ce.waiting.get(name).promise;
    }
    upgrade(root) { ceScan(root); }
  }
  W('CustomElementRegistry', CustomElementRegistry);
  W('customElements', new CustomElementRegistry());
  value(E, 'attachInternals', function () {
    const el = this;
    return { form: null, labels: [], states: new Set(), validity: { valid: true }, validationMessage: '', willValidate: false,
      shadowRoot: el.shadowRoot, setFormValue() {}, setValidity() {}, checkValidity: () => true, reportValidity: () => true };
  });
  W('ElementInternals', function ElementInternals() { illegal(); });

  // --- <img> loading: an image loads when it gets a src (or srcset), in the document or not (new Image()),
  // then fires load (with its natural size) or error, as in a browser. The engine downloads it once, for this
  // and for drawing.
  const images = new WeakMap();
  function imageInfo(el) {
    let st = images.get(el);
    if (!st) { st = { started: false, url: '', complete: true, ok: false, w: 0, h: 0, waiters: [] }; images.set(el, st); }
    return st;
  }
  // The state as scripts see it: an image with a source whose load the engine has not started yet (still
  // being parsed, or never inserted) starts it now.
  function imageState(el) {
    const st = imageInfo(el);
    if (!st.started && imageSource(el)) updateImage(el);
    return st;
  }
  // The candidates of a srcset: [address, 'w' or 'x', number].
  const candidatesOf = (set) => {
    const out = [];
    for (let i = 0; i < set.length;) {
      while (i < set.length && /[\s,]/.test(set[i])) i++;
      const from = i;
      while (i < set.length && !/\s/.test(set[i])) i++;
      let url = set.slice(from, i), what = '';
      if (!url) break;
      if (url.endsWith(',')) url = url.replace(/,+$/, '');
      else {
        for (let depth = 0; i < set.length && (depth || set[i] !== ','); i++) { depth += set[i] === '(' ? 1 : set[i] === ')' ? -1 : 0; what += set[i]; }
      }
      const m = /^\s*(?:([\d.]+(?:e[+-]?\d+)?)([wx])(?:\s+\d+h)?)?\s*$/i.exec(what);
      if (m && url) out.push([url, m[2] ? m[2].toLowerCase() : 'x', m[1] ? Number(m[1]) : 1]);
    }
    return out;
  };
  // A length as sizes has them, in pixels: units and calc().
  const cssPixels = (text) => {
    const unit = { px: 1, vw: G.innerWidth / 100, vh: G.innerHeight / 100, svw: G.innerWidth / 100, dvw: G.innerWidth / 100, em: 16, rem: 16, pt: 4 / 3, cm: 96 / 2.54, mm: 96 / 25.4, in: 96,
      vmin: Math.min(G.innerWidth, G.innerHeight) / 100, vmax: Math.max(G.innerWidth, G.innerHeight) / 100 };
    const toks = text.toLowerCase().match(/[\d.]+(?:e[+-]?\d+)?[a-z%]*|[a-z-]+\(|[-+*/(),]/g) || [];
    let i = 0;
    const list = (end) => { const v = [sum()]; while (toks[i] === ',') { i++; v.push(sum()); } if (toks[i] === end) i++; return v; };
    const one = () => {
      const t = toks[i++];
      if (t === undefined) return NaN;
      if (t === '-') return -one();
      if (t === '+') return one();
      if (t === '(') return list(')')[0];
      if (t.endsWith('(')) {
        const v = list(')');
        return t === 'calc(' ? v[0] : t === 'min(' ? Math.min(...v) : t === 'max(' ? Math.max(...v) : t === 'clamp(' ? Math.max(v[0], Math.min(v[1], v[2])) : NaN;
      }
      const m = /^([\d.]+(?:e[+-]?\d+)?)([a-z%]*)$/.exec(t);
      return m ? Number(m[1]) * (m[2] ? unit[m[2]] ?? NaN : 1) : NaN;
    };
    const product = () => { let v = one(); while (toks[i] === '*' || toks[i] === '/') v = toks[i++] === '*' ? v * one() : v / one(); return v; };
    const sum = () => { let v = product(); while (toks[i] === '+' || toks[i] === '-') v = toks[i++] === '+' ? v + product() : v - product(); return v; };
    const v = sum();
    return i === toks.length && v >= 0 ? v : NaN;
  };
  const widthFrom = (sizes) => {
    let depth = 0, part = '';
    for (const c of (sizes || '') + ',') {
      if (c !== ',' || depth) { depth += c === '(' ? 1 : c === ')' ? -1 : 0; part += c; continue; }
      const m = /^\s*(.*?)\s*((?:[a-z-]+\((?:[^()]|\([^()]*\))*\)|[\d.]+[a-z]+|0))\s*$/is.exec(part);
      part = '';
      if (!m) continue;
      const v = cssPixels(m[2]);
      if (!isNaN(v) && (!m[1] || G.matchMedia(m[1]).matches)) return v;
    }
    return G.innerWidth;
  };
  // The address to load and how many pixels of it make one of CSS: by <picture>'s <source>s, srcset and sizes, else src.
  const shownTypes = /^image\/(png|apng|jpe?g|pjpeg|gif|webp|bmp|svg\+xml)$/i;
  const chooseImage = (el) => {
    const pick = (set, sizes, src) => {
      let all = candidatesOf(set || '');
      const wide = all.some(([, unit]) => unit === 'w') ? widthFrom(sizes) : 0;
      if (src && !wide && !all.some(([, , n]) => n === 1)) all.push([src, 'x', 1]);
      all = all.map(([url, unit, n]) => ({ url, density: unit === 'w' ? n / (wide || 1) : n })).filter((c) => c.density > 0).sort((a, b) => a.density - b.density);
      if (!all.length) return null;
      const want = G.devicePixelRatio || 1;
      return all.find((c) => c.density >= want * 0.98) || all[all.length - 1];
    };
    const up = el.parentNode;
    if (up && up.localName === 'picture') {
      for (const s of up.children) {
        if (s === el) break;
        if (s.localName !== 'source' || !s.getAttribute('srcset')) continue;
        const type = s.getAttribute('type'), media = s.getAttribute('media');
        if ((type && !shownTypes.test(type.trim().split(';')[0])) || (media && !G.matchMedia(media).matches)) continue;
        const c = pick(s.getAttribute('srcset'), s.getAttribute('sizes'), '');
        if (c) return c;
      }
    }
    const src = toStr(el.getAttribute('src')).trim();
    return pick(el.getAttribute('srcset'), el.getAttribute('sizes'), src) || (src ? { url: src, density: 1 } : null);
  };
  const imageSource = (el) => (chooseImage(el) || { url: '' }).url;
  const updateImage = (el) => {
    const st = imageInfo(el);
    st.started = true;
    const chosen = chooseImage(el);
    const url = chosen ? native.resolve(chosen.url) || '' : '';
    const density = chosen ? chosen.density : 1;
    native.imageChosen(el, url, density);  // the layout shows the same
    if (url === st.url && (url !== '' || st.complete)) return;
    st.url = url; st.w = 0; st.h = 0;
    const settle = (ok) => {
      st.complete = true; st.ok = ok;
      const waiters = st.waiters; st.waiters = [];
      for (const w of waiters) w(ok);
      dispatch(el, new Event(ok ? 'load' : 'error'));
    };
    if (!url) {
      st.complete = true; st.ok = false;
      // A src that is set but empty fires error; no src at all fires nothing.
      if (el.hasAttribute('src') || el.hasAttribute('srcset')) G.setTimeout(() => { if (st.url === '') settle(false); }, 0);
      return;
    }
    st.complete = false; st.ok = false;
    if (url.startsWith('blob:') && blobs.has(url)) native.keepImage(url, blobs.get(url)._bytes);
    native.loadImage(url, (ok, w, h) => {
      if (st.url !== url) return;  // the source changed meanwhile
      st.w = Math.trunc(w / density + 1e-3); st.h = Math.trunc(h / density + 1e-3);
      st.clean = ok && native.imageClean(url, el.hasAttribute('crossorigin'));
      settle(ok);
    });
  };

  // --- Members on the interfaces the DOM standard puts them on. The engine defines most on Node;
  // polyfills (ShadyDOM, zone.js) read built-in methods from Element.prototype, Document.prototype and so
  // on, and find nothing there otherwise.
  {
    const P = (C) => C.prototype;
    const parentNode = [Element, Document, DocumentFragment];
    const homes = {
      tagName: [Element], localName: [Element], outerHTML: [Element], insertAdjacentHTML: [Element],
      innerHTML: [Element, ShadowRoot],
      getAttributeNames: [Element], getAttribute: [Element], setAttribute: [Element], removeAttribute: [Element],
      hasAttribute: [Element], matches: [Element], closest: [Element],
      firstElementChild: parentNode, lastElementChild: parentNode, children: parentNode, childElementCount: parentNode,
      querySelector: parentNode, querySelectorAll: parentNode,
      nextElementSibling: [Element, CharacterData], previousElementSibling: [Element, CharacterData],
      remove: [Element, CharacterData, DocumentType],
      getElementsByTagName: [Element, Document], getElementsByClassName: [Element, Document],
      getElementById: [Document, DocumentFragment],
      documentElement: [Document], head: [Document], body: [Document], createElement: [Document],
      createTextNode: [Document], createComment: [Document], createDocumentFragment: [Document], write: [Document],
      data: [CharacterData],
    };
    for (const name in homes) {
      const d = Object.getOwnPropertyDescriptor(P(Node), name);
      if (!d) continue;
      for (const C of homes[name]) if (!Object.prototype.hasOwnProperty.call(P(C), name)) Object.defineProperty(P(C), name, d);
      delete P(Node)[name];
    }
    const constants = ['ELEMENT_NODE', 'ATTRIBUTE_NODE', 'TEXT_NODE', 'CDATA_SECTION_NODE', 'ENTITY_REFERENCE_NODE', 'ENTITY_NODE',
      'PROCESSING_INSTRUCTION_NODE', 'COMMENT_NODE', 'DOCUMENT_NODE', 'DOCUMENT_TYPE_NODE', 'DOCUMENT_FRAGMENT_NODE', 'NOTATION_NODE'];
    constants.forEach((k, i) => { Object.defineProperty(Node, k, { value: i + 1 }); Object.defineProperty(P(Node), k, { value: i + 1 }); });
    [['DOCUMENT_POSITION_DISCONNECTED', 1], ['DOCUMENT_POSITION_PRECEDING', 2], ['DOCUMENT_POSITION_FOLLOWING', 4],
     ['DOCUMENT_POSITION_CONTAINS', 8], ['DOCUMENT_POSITION_CONTAINED_BY', 16], ['DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC', 32]]
      .forEach(([k, v]) => { Object.defineProperty(Node, k, { value: v }); Object.defineProperty(P(Node), k, { value: v }); });
    if (!('baseURI' in P(Node))) define(P(Node), 'baseURI', function () { return document.baseURI || G.location.href; });
    const XHTML = 'http://www.w3.org/1999/xhtml';
    value(P(Node), 'lookupNamespaceURI', function (prefix) { return prefix ? null : (this instanceof Element || this instanceof Document ? XHTML : null); });
    value(P(Node), 'lookupPrefix', function () { return null; });
    value(P(Node), 'isDefaultNamespace', function (ns) { return (ns || null) === this.lookupNamespaceURI(null); });
  }

  {
    const EP = Element.prototype;
    const set = EP.setAttribute, remove = EP.removeAttribute;
    const watch = (el, name) => {
      if (el instanceof HTMLImageElement && /^(src|srcset|sizes)$/i.test(String(name))) updateImage(el);
      if (el.localName === 'source' && el.parentNode && el.parentNode.localName === 'picture' && /^(srcset|sizes|media|type)$/i.test(String(name))) { const img = el.parentNode.querySelector('img'); if (img) updateImage(img); }
      if (el instanceof HTMLCanvasElement && /^(width|height)$/i.test(String(name))) canvasSized(el);
    };
    value(EP, 'setAttribute', function (name, v) {
      // A field with a text typed that becomes a button or a box keeps it as its value.
      if (this instanceof HTMLInputElement && /^type$/i.test(String(name)) && holdsText(this) && fields.get(this)?.text !== undefined && !typedText.test(String(v).toLowerCase()) && inputTypes.has(String(v).toLowerCase())) set.call(this, 'value', rawText(this));
      const r = set.call(this, name, v); watch(this, name); return r; });
    value(EP, 'removeAttribute', function (name) { const r = remove.call(this, name); watch(this, name); return r; });
  }

  // --- SVG's elements: their classes, what their attributes say, and the lengths and boxes of shapes ------
  {
    const animated = (name, make) => { const C = { [name]: class { constructor() { illegal(); } } }[name]; W(name, C); return (el, attr) => Object.defineProperties(Object.create(C.prototype), Object.getOwnPropertyDescriptors(make(el, attr))); };
    const both = (o) => Object.defineProperty(Object.defineProperty({}, 'baseVal', { ...o, enumerable: true }), 'animVal', { get: o.get, enumerable: true });
    const text = animated('SVGAnimatedString', (el, attr) => both({ get: () => el.getAttribute(attr) ?? (attr === 'href' ? el.getAttribute('xlink:href') : null) ?? '', set: (v) => el.setAttribute(attr, toStr(v)) }));
    const amount = animated('SVGAnimatedLength', (el, attr) => both({ get: () => {
      const read = () => /^\s*([-+.\de]+)\s*([a-z%]*)/i.exec(el.getAttribute(attr) ?? (/^(width|height)$/.test(attr) ? '100%' : '0')) || ['', '0', ''];
      return { get value() {
        const [, n, unit] = read(), svg = el.localName === 'svg' ? null : el.ownerSVGElement, box = svg && viewBox(svg);
        if (unit === '%') { const b = box || (el.localName === 'svg' ? el : svg || el).getBoundingClientRect(); return n / 100 * (/^(y|cy|y1|y2|height|ry)$/.test(attr) ? b.height : b.width); }
        return +n * ({ em: 16, rem: 16, cm: 96 / 2.54, mm: 96 / 25.4, in: 96, pt: 96 / 72, pc: 16 }[unit] || 1);
      }, set value(v) { el.setAttribute(attr, String(v)); }, get valueInSpecifiedUnits() { return +read()[1]; }, get valueAsString() { return read()[1] + read()[2]; }, set valueAsString(v) { el.setAttribute(attr, v); },
      get unitType() { return Math.max(1, ['', '', '%', 'em', 'ex', 'px', 'cm', 'mm', 'in', 'pt', 'pc'].indexOf(read()[2])); } };
    } }));
    const viewBox = (el) => { const v = (el.getAttribute('viewBox') || '').trim().split(/[\s,]+/).map(Number); return v.length === 4 && v.every(isFinite) ? { x: v[0], y: v[1], width: v[2], height: v[3] } : null; };
    const Graphics = sub('SVGGraphicsElement', SVGElement), Geometry = sub('SVGGeometryElement', Graphics), TextContent = sub('SVGTextContentElement', Graphics), Positioned = sub('SVGTextPositioningElement', TextContent), Gradient = sub('SVGGradientElement', SVGElement), Animation = sub('SVGAnimationElement', SVGElement);
    const kinds = [[Graphics, 'svg:SVG g:G defs:Defs use:Use image:Image switch:Switch foreignObject:ForeignObject a:A symbol:Symbol'], [Geometry, 'path:Path rect:Rect circle:Circle ellipse:Ellipse line:Line polyline:Polyline polygon:Polygon'],
      [Positioned, 'text:Text tspan:TSpan'], [TextContent, 'textPath:TextPath'], [Gradient, 'linearGradient:LinearGradient radialGradient:RadialGradient'], [Animation, 'animate:Animate animateTransform:AnimateTransform animateMotion:AnimateMotion set:Set'],
      [SVGElement, 'stop:Stop clipPath:ClipPath mask:Mask pattern:Pattern marker:Marker style:Style script:Script title:Title desc:Desc metadata:Metadata view:View filter:Filter mpath:MPath ' +
        'Blend ColorMatrix ComponentTransfer Composite ConvolveMatrix DiffuseLighting DisplacementMap DistantLight DropShadow Flood FuncA FuncB FuncG FuncR GaussianBlur Image Merge MergeNode Morphology Offset PointLight SpecularLighting SpotLight Tile Turbulence'.split(' ').map((n) => `fe${n}:FE${n}`).join(' ')]];
    for (const [parent, names] of kinds) for (const [tag, name] of names.split(' ').map((n) => n.split(':'))) svgTags.set(tag.toLowerCase(), sub(`SVG${name}Element`, parent).prototype);

    const S = SVGElement.prototype;
    define(S, 'className', function () { return text(this, 'class'); }, () => {});
    define(S, 'classList', function () { return new DOMTokenList(this, 'class'); }, function (v) { this.setAttribute('class', toStr(v)); });
    define(S, 'ownerSVGElement', function () { for (let e = this.parentNode; e && e.nodeType === 1; e = e.parentNode) if (e.localName === 'svg') return e; return null; });
    define(S, 'viewportElement', function () { return this.ownerSVGElement; });
    define(S, 'tabIndex', function () { const n = parseInt(this.getAttribute('tabindex'), 10); return isNaN(n) ? (this.localName === 'a' && this.href.baseVal ? 0 : -1) : n; }, function (v) { this.setAttribute('tabindex', String(+v || 0)); });
    for (const k of ['nonce', 'autofocus']) { const d = Object.getOwnPropertyDescriptor(HTMLElement.prototype, k); if (d) Object.defineProperty(S, k, d); }
    for (const k of Object.getOwnPropertyNames(HTMLElement.prototype)) if (k.startsWith('on')) Object.defineProperty(S, k, Object.getOwnPropertyDescriptor(HTMLElement.prototype, k));
    const has = (tags, attrs, make) => { for (const t of tags.split(' ')) for (const k of attrs.split(' ')) define(svgTags.get(t), k, function () { return make(this, k); }, () => {}); };
    has('svg rect image foreignobject use mask pattern filter', 'x y width height', amount);
    has('rect ellipse', 'rx ry', amount); has('circle ellipse radialgradient', 'cx cy', amount); has('circle radialgradient', 'r', amount); has('radialgradient', 'fx fy', amount); has('line lineargradient', 'x1 y1 x2 y2', amount);
    has('a use image lineargradient radialgradient pattern textpath script mpath', 'href', text); has('a', 'target', text);
    has('svg symbol pattern marker view', 'viewBox', (el) => both({ get: () => viewBox(el) || new G.DOMRect(0, 0, 0, 0) }));
    define(svgTags.get('style'), 'sheet', Object.getOwnPropertyDescriptor(byTag.get('style'), 'sheet').get);

    // A shape as lines: lists of points, one for each part of it. Curves are cut finely enough to measure.
    const flat = (d) => {
      const out = [], t = String(d).match(/[a-z]|[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi) || [];
      let i = 0, x = 0, y = 0, sx = 0, sy = 0, cx = 0, cy = 0, cmd = '', last = '', line = null;
      const to = (a, b) => { if (!line) out.push(line = [[x, y]]); line.push([x = a, y = b]); };
      const curve = (at) => { for (let k = 1; k <= 64; k++) { const [a, b] = at(k / 64); to(a, b); } };
      const number = () => +t[i++];
      const flag = () => { const s = t[i]; if (s.length > 1 && /^[01]/.test(s)) { t[i] = s.slice(1); return +s[0]; } i++; return +s; };  // ("a1 1 0 0110 10")
      while (i < t.length) {
        if (/[a-z]/i.test(t[i])) cmd = t[i++]; else if (cmd === 'M') cmd = 'L'; else if (cmd === 'm') cmd = 'l'; else if (!cmd || /z/i.test(cmd)) break;
        const c = cmd.toUpperCase(), rel = c !== cmd, ox = rel ? x : 0, oy = rel ? y : 0, p = () => [number() + ox, number() + oy];
        if (c === 'Z') { if (line) to(sx, sy); x = sx; y = sy; line = null; } else if (c === 'M') { [x, y] = p(); sx = x; sy = y; out.push(line = [[x, y]]); } else if (c === 'L') to(...p());
        else if (c === 'H') to(number() + ox, y); else if (c === 'V') to(x, number() + oy);
        else if (c === 'C' || c === 'S') {
          const [a, b] = [x, y], [x1, y1] = c === 'C' ? p() : /[CS]/.test(last) ? [2 * x - cx, 2 * y - cy] : [x, y], [x2, y2] = p(), [x3, y3] = p();
          curve((k) => { const m = 1 - k; return [m * m * m * a + 3 * m * m * k * x1 + 3 * m * k * k * x2 + k * k * k * x3, m * m * m * b + 3 * m * m * k * y1 + 3 * m * k * k * y2 + k * k * k * y3]; }); cx = x2; cy = y2;
        } else if (c === 'Q' || c === 'T') {
          const [a, b] = [x, y], [x1, y1] = c === 'Q' ? p() : /[QT]/.test(last) ? [2 * x - cx, 2 * y - cy] : [x, y], [x2, y2] = p();
          curve((k) => { const m = 1 - k; return [m * m * a + 2 * m * k * x1 + k * k * x2, m * m * b + 2 * m * k * y1 + k * k * y2]; }); cx = x1; cy = y1;
        } else if (c === 'A') {
          let rx = Math.abs(number()), ry = Math.abs(number()); const f = number() * Math.PI / 180, large = flag(), sweep = flag(), [a, b] = [x, y], [x2, y2] = p();
          if (!rx || !ry) to(x2, y2); else if (a !== x2 || b !== y2) {
            const cs = Math.cos(f), sn = Math.sin(f), u = cs * (a - x2) / 2 + sn * (b - y2) / 2, v = -sn * (a - x2) / 2 + cs * (b - y2) / 2, l = u * u / rx / rx + v * v / ry / ry;
            if (l > 1) { rx *= Math.sqrt(l); ry *= Math.sqrt(l); }
            const q = (large === sweep ? -1 : 1) * Math.sqrt(Math.max(0, (rx * rx * ry * ry - rx * rx * v * v - ry * ry * u * u) / (rx * rx * v * v + ry * ry * u * u))), uc = q * rx * v / ry, vc = -q * ry * u / rx;
            const from = Math.atan2((v - vc) / ry, (u - uc) / rx); let turn = Math.atan2((-v - vc) / ry, (-u - uc) / rx) - from;
            if (sweep && turn < 0) turn += 2 * Math.PI; else if (!sweep && turn > 0) turn -= 2 * Math.PI;
            const mx = cs * uc - sn * vc + (a + x2) / 2, my = sn * uc + cs * vc + (b + y2) / 2;
            curve((k) => { const w = from + turn * k, h = rx * Math.cos(w), j = ry * Math.sin(w); return [mx + cs * h - sn * j, my + sn * h + cs * j]; });
          }
        } else break;
        last = c;
      }
      return out;
    };
    const val = (el, k) => el[k].baseVal.value;
    const linesOf = (el) => {
      const tag = el.localName, v = (k) => val(el, k);
      if (tag === 'path') return flat(el.getAttribute('d') || '');
      if (tag === 'line') return [[[v('x1'), v('y1')], [v('x2'), v('y2')]]];
      if (tag === 'polyline' || tag === 'polygon') { const n = (el.getAttribute('points') || '').match(/[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi) || []; const p = []; for (let i = 0; i + 1 < n.length; i += 2) p.push([+n[i], +n[i + 1]]); if (tag === 'polygon' && p.length) p.push(p[0]); return p.length ? [p] : []; }
      if (tag === 'rect') {
        const x = v('x'), y = v('y'), w = el.hasAttribute('width') ? v('width') : 0, h = el.hasAttribute('height') ? v('height') : 0, a = el.hasAttribute('rx') ? v('rx') : v('ry'), rx = Math.min(a, w / 2), ry = Math.min(el.hasAttribute('ry') ? v('ry') : a, h / 2), arc = (dx, dy) => (rx && ry ? `a${rx} ${ry} 0 0 1 ${dx} ${dy}` : '');
        return flat(`M${x + rx} ${y}h${w - 2 * rx}${arc(rx, ry)}v${h - 2 * ry}${arc(-rx, ry)}h${2 * rx - w}${arc(-rx, -ry)}v${2 * ry - h}${arc(rx, -ry)}z`);
      }
      if (tag === 'circle' || tag === 'ellipse') { const x = v('cx'), y = v('cy'), rx = tag === 'circle' ? v('r') : v('rx'), ry = tag === 'circle' ? rx : v('ry'); return flat(`M${x + rx} ${y}A${rx} ${ry} 0 0 1 ${x} ${y + ry}A${rx} ${ry} 0 0 1 ${x - rx} ${y}A${rx} ${ry} 0 0 1 ${x} ${y - ry}A${rx} ${ry} 0 0 1 ${x + rx} ${y}z`); }
      return [];
    };
    const matrixOf = (el) => { const m = (el.getAttribute('transform') || '').replace(/(\d)\s+(?=[-+.\d])/g, '$1,').replace(/rotate\(\s*([^,)]+),([^,)]+),([^)]+)\)/g, 'translate($2,$3) rotate($1) translate(calc-$2,calc-$3)').replace(/calc-\s*(-?)/g, (_, s) => (s ? '' : '-'));
      try { return m ? new G.DOMMatrix(m.replace(/translate\(([^,)]+)(?:,([^)]+))?\)/g, (_, a, b) => `translate(${parseFloat(a)}px,${parseFloat(b) || 0}px)`).replace(/(rotate|skewX|skewY)\(([^)]+)\)/g, (_, f, a) => `${f}(${parseFloat(a)}deg)`)) : new G.DOMMatrix(); } catch (e) { return new G.DOMMatrix(); } };
    const around = (points) => {
      let l = Infinity, t = Infinity, r = -Infinity, b = -Infinity;
      for (const [x, y] of points) { l = Math.min(l, x); r = Math.max(r, x); t = Math.min(t, y); b = Math.max(b, y); }
      return l <= r ? new G.DOMRect(l, t, r - l, b - t) : null;
    };
    const boxOf = (el) => {
      const tag = el.localName;
      if (el instanceof Geometry) return around(linesOf(el).flat());
      if (tag === 'image' || tag === 'foreignObject') return new G.DOMRect(val(el, 'x'), val(el, 'y'), val(el, 'width'), val(el, 'height'));
      if (el instanceof TextContent) {
        const c = getComputedStyle(el), size = parseFloat(el.getAttribute('font-size') || c.fontSize) || 16, ctx = document.createElement('canvas').getContext('2d');
        ctx.font = `${el.getAttribute('font-weight') || 400} ${size}px ${el.getAttribute('font-family') || 'sans-serif'}`;
        const w = ctx.measureText(el.textContent.trim()).width, x = (parseFloat(el.getAttribute('x')) || 0) - ({ middle: 0.5, end: 1 }[el.getAttribute('text-anchor')] || 0) * w;
        return new G.DOMRect(x, (parseFloat(el.getAttribute('y')) || 0) - size * 0.9, w, size * 1.15);
      }
      const points = [];
      for (const c of el.children) {
        if (!(c instanceof Graphics) || /^(defs|symbol)$/.test(c.localName)) continue;
        const b = boxOf(c), m = matrixOf(c);
        if (b) for (const [x, y] of [[b.x, b.y], [b.x + b.width, b.y], [b.x, b.y + b.height], [b.x + b.width, b.y + b.height]]) points.push([m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f]);
      }
      return around(points);
    };
    value(Graphics.prototype, 'getBBox', function () { return boxOf(this) || new G.DOMRect(0, 0, 0, 0); });
    value(Geometry.prototype, 'getTotalLength', function () { let n = 0; for (const p of linesOf(this)) for (let i = 1; i < p.length; i++) n += Math.hypot(p[i][0] - p[i - 1][0], p[i][1] - p[i - 1][1]); return n; });
    value(Geometry.prototype, 'getPointAtLength', function (at) {
      let left = Math.max(0, +at || 0), end = [0, 0];
      for (const p of linesOf(this)) for (let i = 0; i < p.length; i++) {
        if (i) { const n = Math.hypot(p[i][0] - p[i - 1][0], p[i][1] - p[i - 1][1]); if (n && n >= left) return new G.DOMPoint(p[i - 1][0] + (p[i][0] - p[i - 1][0]) * left / n, p[i - 1][1] + (p[i][1] - p[i - 1][1]) * left / n); left -= n; }
        end = p[i];
      }
      return new G.DOMPoint(...end);
    });
    value(TextContent.prototype, 'getComputedTextLength', function () { return boxOf(this).width; });
    value(TextContent.prototype, 'getNumberOfChars', function () { return this.textContent.length; });
    // From an element's own coordinates to those of its <svg>, and to the window's.
    value(Graphics.prototype, 'getCTM', function () {
      let m = new G.DOMMatrix(), e = this;
      for (; e && e.localName !== 'svg'; e = e.parentElement) m = matrixOf(e).multiply(m);
      const box = e && viewBox(e);
      if (!e) return null;
      const r = e.getBoundingClientRect();
      if (!box || !box.width || !box.height) return m;
      const how = (e.getAttribute('preserveAspectRatio') || 'xMidYMid').trim(), none = /^none/.test(how), sx = r.width / box.width, sy = r.height / box.height, k = /slice/.test(how) ? Math.max(sx, sy) : Math.min(sx, sy), a = none ? sx : k, d = none ? sy : k;
      const side = (n) => ({ i: 0, d: 0.5, x: 1, a: 1 }[n] ?? 0.5), fx = /xMin/.test(how) ? 0 : /xMax/.test(how) ? 1 : side('d'), fy = /YMin/.test(how) ? 0 : /YMax/.test(how) ? 1 : side('d');
      return new G.DOMMatrix([a, 0, 0, d, (r.width - box.width * a) * fx - box.x * a, (r.height - box.height * d) * fy - box.y * d]).multiply(m);
    });
    value(Graphics.prototype, 'getScreenCTM', function () { const m = this.getCTM(), svg = this.localName === 'svg' ? this : this.ownerSVGElement; if (!m) return null; const r = svg.getBoundingClientRect(); return new G.DOMMatrix([1, 0, 0, 1, r.x, r.y]).multiply(m); });
    const root = svgTags.get('svg');
    value(root, 'createSVGPoint', () => new G.DOMPoint()); value(root, 'createSVGRect', () => new G.DOMRect(0, 0, 0, 0)); value(root, 'createSVGMatrix', () => new G.DOMMatrix());
    value(root, 'getElementById', function (id) { return this.querySelector('#' + CSS.escape(String(id))); });
    for (const k of ['pauseAnimations', 'unpauseAnimations', 'setCurrentTime', 'forceRedraw']) value(root, k, () => {});
    value(root, 'animationsPaused', () => false); value(root, 'getCurrentTime', () => native.now() / 1000);
    for (const k of ['beginElement', 'endElement', 'beginElementAt', 'endElementAt']) value(Animation.prototype, k, () => {});
  }

  // --- hooks for the C++ side ------------------------------------------------------------------
  const plainTags = new Set('abbr acronym address article aside b basefont bdi bdo big center cite code dd dfn dt em figcaption figure footer header hgroup i kbd main mark nav nobr noembed noframes noscript plaintext rb rp rt rtc ruby s samp search section small strike strong sub summary sup tt u var wbr'.split(' '));
  const protoFor = (type, tag, space) => {
    switch (type) {
      case 1:
        if (space) return space === 1 ? svgTags.get(tag) || SVGElement.prototype : space === 2 ? MathMLElement.prototype : Element.prototype;
        return byTag.get(tag) || (tag.includes('-') || plainTags.has(tag) ? HTMLElement.prototype : HTMLUnknownElement.prototype);
      case 3: return Text.prototype;
      case 4: return Text.prototype;
      case 8: return Comment.prototype;
      case 9: return HTMLDocument.prototype;
      case 10: return DocumentType.prototype;
      case 11: return DocumentFragment.prototype;
      default: return Node.prototype;
    }
  };
  // Functions need the arguments the standards say, as their first ones.
  const arity = (label, owner, list) => {
    if (!owner) return;
    for (const item of list.split(' ')) {
      const [name, count] = item.split(':'), n = +count;
      let o = owner;
      while (o && !Object.prototype.hasOwnProperty.call(o, name)) o = Object.getPrototypeOf(o);
      const d = o && o !== Object.prototype ? Object.getOwnPropertyDescriptor(o, name) : null;
      if (!d || typeof d.value !== 'function') continue;
      const f = d.value;
      const strict = { [name](...args) { if (args.length < n) throw tooFew(`execute '${name}' on '${label}'`, n, args.length); return f.apply(this, args); } }[name];
      Object.defineProperty(strict, 'length', { value: n, configurable: true });
      Object.defineProperty(o, name, { ...d, value: strict });
    }
  };
  // window.history and the like belong to classes, whose prototypes have their methods: scripts take them from there.
  for (const [name, o] of [['History', G.history], ['Navigator', navigator], ['Screen', G.screen], ['Crypto', G.crypto], ['Performance', G.performance], ['DOMImplementation', implementation]]) {
    if (!o || Object.getPrototypeOf(o) !== Object.prototype) continue;
    const C = typeof G[name] === 'function' ? G[name] : { [name]: function () { illegal(); } }[name];
    for (const k of Reflect.ownKeys(o)) {
      const d = Object.getOwnPropertyDescriptor(o, k);
      if (typeof k !== 'string' || (!d.get && typeof d.value !== 'function')) continue;
      Object.defineProperty(C.prototype, k, d);
      delete o[k];
    }
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    Object.setPrototypeOf(o, C.prototype);
    W(name, C);
  }

  // --- more of the DOM: tables, attributes as nodes, XPath and smaller things ------------------------
  {
    const proto = (name) => G[name] && G[name].prototype;
    const kids = (el, ...names) => Array.from(el.children).filter((c) => names.includes(c.localName));
    const make = (el, name) => el.ownerDocument.createElement(name);
    const at = (list, i, what) => {  // where a new one goes: -1 and the length are the end
      i = Math.trunc(Number(i)) || 0;
      if (i < -1 || i > list.length) throw new DOMException(`Failed to execute '${what}': The index provided (${i}) is outside the range [-1, ${list.length}].`, 'IndexSizeError');
      return i === -1 ? list.length : i;
    };
    const drop = (list, i, what) => {
      i = Math.trunc(Number(i)) || 0;
      if (i < -1 || i >= list.length) throw new DOMException(`Failed to execute '${what}': The index provided (${i}) is outside the range [0, ${list.length}).`, 'IndexSizeError');
      const el = i === -1 ? list[list.length - 1] : list[i];
      if (el) el.remove();
    };
    const table = proto('HTMLTableElement'), section = proto('HTMLTableSectionElement'), row = proto('HTMLTableRowElement'), cell = proto('HTMLTableCellElement');
    // The table's rows: those of <thead>, then its own and those of <tbody>, then those of <tfoot>.
    const rowsOf = (t) => {
      const some = (n) => kids(t, n).flatMap((s) => kids(s, 'tr'));
      return some('thead').concat(Array.from(t.children).flatMap((c) => (c.localName === 'tr' ? [c] : c.localName === 'tbody' ? kids(c, 'tr') : [])), some('tfoot'));
    };
    define(table, 'rows', function () { return liveOf(() => rowsOf(this)); });
    define(table, 'tBodies', function () { return liveOf(() => kids(this, 'tbody')); });
    const part = (prop, name, made, gone, place) => {
      const put = (t, el) => { const old = kids(t, name)[0]; if (old) old.remove(); if (el) t.insertBefore(el, place(t)); return el; };
      define(table, prop, function () { return kids(this, name)[0] || null; }, function (el) { put(this, el); });
      value(table, made, function () { return kids(this, name)[0] || put(this, make(this, name)); });
      value(table, gone, function () { const el = kids(this, name)[0]; if (el) el.remove(); });
    };
    part('caption', 'caption', 'createCaption', 'deleteCaption', (t) => t.firstChild);
    part('tHead', 'thead', 'createTHead', 'deleteTHead', (t) => Array.from(t.children).find((c) => c.localName !== 'caption' && c.localName !== 'colgroup') || null);
    part('tFoot', 'tfoot', 'createTFoot', 'deleteTFoot', () => null);
    value(table, 'createTBody', function () { const b = make(this, 'tbody'), last = kids(this, 'tbody').pop(); this.insertBefore(b, last ? last.nextSibling : null); return b; });
    value(table, 'insertRow', function insertRow(i = -1) {
      const all = rowsOf(this), n = at(all, i, "insertRow' on 'HTMLTableElement"), tr = make(this, 'tr');
      if (!all.length) (kids(this, 'tbody').pop() || this.appendChild(make(this, 'tbody'))).appendChild(tr);
      else if (n === all.length) all[n - 1].parentNode.appendChild(tr);
      else all[n].parentNode.insertBefore(tr, all[n]);
      return tr;
    });
    value(table, 'deleteRow', function deleteRow(i) { drop(rowsOf(this), i, "deleteRow' on 'HTMLTableElement"); });
    if (section) {
      define(section, 'rows', function () { return liveOf(() => kids(this, 'tr')); });
      value(section, 'insertRow', function insertRow(i = -1) { const all = kids(this, 'tr'), n = at(all, i, "insertRow' on 'HTMLTableSectionElement"); return this.insertBefore(make(this, 'tr'), all[n] || null); });
      value(section, 'deleteRow', function deleteRow(i) { drop(kids(this, 'tr'), i, "deleteRow' on 'HTMLTableSectionElement"); });
    }
    const cells = (tr) => kids(tr, 'td', 'th');
    define(row, 'cells', function () { return liveOf(() => cells(this)); });
    define(row, 'rowIndex', function () { const t = this.closest('table'); return t ? rowsOf(t).indexOf(this) : -1; });
    define(row, 'sectionRowIndex', function () { return this.parentNode && this.parentNode.nodeType === 1 ? kids(this.parentNode, 'tr').indexOf(this) : -1; });
    value(row, 'insertCell', function insertCell(i = -1) { const all = cells(this), n = at(all, i, "insertCell' on 'HTMLTableRowElement"); return this.insertBefore(make(this, 'td'), all[n] || null); });
    value(row, 'deleteCell', function deleteCell(i) { drop(cells(this), i, "deleteCell' on 'HTMLTableRowElement"); });
    define(cell, 'cellIndex', function () { return this.parentNode && this.parentNode.localName === 'tr' ? cells(this.parentNode).indexOf(this) : -1; });
    for (const [k, most] of [['colSpan', 1000], ['rowSpan', 65534]]) {
      define(cell, k, function () { const v = parseInt(this.getAttribute(k), 10); return v > 0 || (v === 0 && k === 'rowSpan') ? Math.min(v, most) : 1; }, function (v) { this.setAttribute(k.toLowerCase(), String(v >>> 0)); });
    }
    for (const k of ['headers', 'scope', 'abbr']) reflect(cell, k);

    // Attributes that are properties too, where nothing more is behind them.
    for (const [names, strings, urls, numbers, flags] of [
      ['HTMLAnchorElement HTMLAreaElement', 'hreflang type ping referrerPolicy charset coords name rev shape alt', '', '', ''],
      ['HTMLLinkElement', 'hreflang media as integrity imageSrcset imageSizes referrerPolicy crossOrigin charset rev target type rel fetchPriority', '', '', 'disabled'],
      ['HTMLStyleElement', 'media type', '', '', ''],
      ['HTMLScriptElement', 'integrity referrerPolicy fetchPriority charset event', '', '', 'noModule'],
      ['HTMLMetaElement', 'media scheme name content', '', '', ''],
      ['HTMLImageElement', 'fetchPriority useMap name align border', 'longDesc lowsrc', 'hspace vspace', 'isMap'],
      ['HTMLInputElement', 'alt dirName useMap align', 'src', 'height width', 'formNoValidate'],
      ['HTMLTextAreaElement', 'wrap dirName', '', '', ''],
      ['HTMLButtonElement', 'formTarget', '', '', 'formNoValidate'],
      ['HTMLFormElement', 'acceptCharset autocomplete rel', '', '', ''],
      ['HTMLIFrameElement', 'align marginHeight marginWidth scrolling frameBorder allow referrerPolicy loading', 'longDesc', '', 'allowFullscreen'],
      ['HTMLOListElement', 'type', '', '', 'reversed compact'], ['HTMLUListElement', 'type', '', '', 'compact'], ['HTMLLIElement', 'type', '', 'value', ''],
      ['HTMLDivElement HTMLParagraphElement HTMLHeadingElement', 'align', '', '', ''], ['HTMLBRElement', 'clear', '', '', ''], ['HTMLHRElement', 'align color size width', '', '', 'noShade'], ['HTMLPreElement', '', '', 'width', ''],
      ['HTMLTableElement', 'align bgColor border cellPadding cellSpacing frame rules summary width', '', '', ''], ['HTMLTableRowElement', 'align bgColor vAlign ch chOff', '', '', ''],
      ['HTMLTableCellElement', 'align axis bgColor ch chOff height vAlign width', '', '', 'noWrap'], ['HTMLTableSectionElement', 'align vAlign ch chOff', '', '', ''], ['HTMLBodyElement', 'background bgColor text link vLink aLink', '', '', ''],
      ['HTMLSourceElement', 'sizes', '', 'width height', ''], ['HTMLEmbedElement', 'type width height align name', 'src', '', ''], ['HTMLObjectElement', 'type name useMap width height align archive border code codeType standby', 'data codeBase', 'hspace vspace', 'declare'],
      ['HTMLVideoElement', '', '', '', 'disablePictureInPicture'], ['HTMLMediaElement', '', '', '', 'disableRemotePlayback'], ['HTMLBaseElement', 'target', '', '', ''],
    ]) for (const n of names.split(' ')) {
      const p = proto(n), at = { acceptCharset: 'accept-charset' };
      if (p) for (const [list, kind] of [[strings, 'string'], [urls, 'url'], [numbers, 'int'], [flags, 'bool']]) for (const k of list.split(' ')) if (k && !(k in p)) reflect(p, k, at[k] || k.toLowerCase(), kind);
    }
    define(proto('HTMLOListElement'), 'start', function () { const v = parseInt(this.getAttribute('start'), 10); return isNaN(v) ? 1 : v; }, function (v) { this.setAttribute('start', toStr(v)); });
    if (!('text' in proto('HTMLAnchorElement'))) define(proto('HTMLAnchorElement'), 'text', function () { return this.textContent; }, function (v) { this.textContent = toStr(v); });

    define(proto('HTMLLabelElement'), 'control', function () {
      const labelable = 'button,input:not([type=hidden]),meter,output,progress,select,textarea';
      if (!this.hasAttribute('for')) return this.querySelector(labelable);
      const el = this.getRootNode().getElementById?.(this.getAttribute('for'));
      return el && el.matches(labelable) ? el : null;
    });
    define(proto('HTMLLabelElement'), 'form', function () { const c = this.control; return c ? c.form : null; });
    const dated = { date: /^\d{4,}-\d\d-\d\d$/, month: /^\d{4,}-\d\d$/, time: /^\d\d:\d\d(:\d\d(\.\d+)?)?$/ };
    define(proto('HTMLInputElement'), 'valueAsDate', function () {
      const v = this.value;
      if (!dated[this.type] || !dated[this.type].test(v)) return null;
      const d = new Date(this.type === 'time' ? `1970-01-01T${v}Z` : this.type === 'month' ? v + '-01' : v);
      return isNaN(d) ? null : d;
    }, function (d) {
      if (!dated[this.type]) throw new DOMException("Failed to set the 'valueAsDate' property on 'HTMLInputElement': This input element does not support Date values.", 'InvalidStateError');
      const s = d === null || isNaN(d) ? '' : d.toISOString();
      this.value = this.type === 'time' ? s.slice(11, 16) : s.slice(0, this.type === 'month' ? 7 : 10);
    });
    for (const [k, i] of [['x', 0], ['y', 1]]) define(proto('HTMLImageElement'), k, function () { const r = this.getBoundingClientRect(); return Math.round(i ? r.top + G.scrollY : r.left + G.scrollX); });

    // Attributes as nodes. One of an element says and changes what the element has.
    class Attr extends Node {
      constructor() { illegal(); }
      get value() { return this._el ? toStr(this._el.getAttribute(this.name)) : this._v; }
      set value(v) { if (this._el) this._el.setAttribute(this.name, toStr(v)); else this._v = toStr(v); }
      get ownerElement() { return this._el; }
      get nodeType() { return 2; }
      get nodeName() { return this.name; }
      get nodeValue() { return this.value; }
      set nodeValue(v) { this.value = v; }
      get textContent() { return this.value; }
      set textContent(v) { this.value = v; }
      get specified() { return true; }
      get ownerDocument() { return document; }
      get parentNode() { return null; }
      get parentElement() { return null; }
      get isConnected() { return !!this._el && this._el.isConnected; }
      cloneNode() { return attr(this.name, null, this.value); }
    }
    const attr = (name, el, v = '') => {
      const a = Object.create(Attr.prototype), colon = name.indexOf(':');
      const fixed = { name, localName: name.slice(colon + 1), prefix: colon > 0 ? name.slice(0, colon) : null, namespaceURI: null };
      for (const k in fixed) Object.defineProperty(a, k, { value: fixed[k], enumerable: true });
      value(a, '_el', el);
      value(a, '_v', v);
      return a;
    };
    const attrs = new WeakMap();  // element -> the nodes given out, by name
    const attrOf = (el, name) => {
      let all = attrs.get(el);
      if (!all) attrs.set(el, all = new Map());
      if (!all.has(name)) all.set(name, attr(name, el));
      return all.get(name);
    };
    const forget = (el, name) => {
      const a = attrOf(el, name), v = el.getAttribute(name);
      el.removeAttribute(name);
      attrs.get(el).delete(name);
      a._v = toStr(v);
      a._el = null;
      return a;
    };
    W('Attr', Attr);
    class NamedNodeMap { constructor() { illegal(); } }
    W('NamedNodeMap', NamedNodeMap);
    const mapped = (k) => { const f = { [k](...a) { return maps.get(this)[k](...a); } }[k]; value(NamedNodeMap.prototype, k, f); };
    const maps = new WeakMap();  // a map -> what it does
    for (const k of ['item', 'getNamedItem', 'getNamedItemNS', 'setNamedItem', 'setNamedItemNS', 'removeNamedItem', 'removeNamedItemNS']) mapped(k);
    define(NamedNodeMap.prototype, 'length', function () { return maps.get(this).all().length; });
    value(NamedNodeMap.prototype, Symbol.iterator, function* () { for (let i = 0; i < this.length; i++) yield this[i]; });
    const taken = (el, n) => {
      if (!el.hasAttribute(n)) throw new DOMException(`Failed to execute 'removeNamedItem' on 'NamedNodeMap': No item with name '${n}' was found.`, 'NotFoundError');
      return forget(el, String(n).toLowerCase());
    };
    const givenOut = new WeakMap();  // element -> its map
    define(E, 'attributes', function () {
      const el = this;
      let map = givenOut.get(el);
      if (map) return map;
      const all = () => el.getAttributeNames(), one = (n) => el.getAttributeNode(n), set = (a) => el.setAttributeNode(a), at = (i) => { const n = all()[i]; return n === undefined ? undefined : attrOf(el, n); };
      map = new Proxy(Object.create(NamedNodeMap.prototype), {
        get: (o, k) => (typeof k !== 'string' || k in o ? Reflect.get(o, k, map) : /^\d+$/.test(k) ? at(k) : el.hasAttribute(k) ? one(k) : undefined),
        has: (o, k) => k in o || (typeof k === 'string' && (/^\d+$/.test(k) ? k < all().length : el.hasAttribute(k))),
        ownKeys: () => { const n = all(); return [...n.keys()].map(String).concat(n); },
        getOwnPropertyDescriptor: (o, k) => { const v = typeof k !== 'string' ? undefined : /^\d+$/.test(k) ? at(k) : el.hasAttribute(k) ? one(k) : undefined; return v && { value: v, enumerable: /^\d+$/.test(k), configurable: true, writable: false }; },
      });
      maps.set(map, { all, item: (i) => at(i >>> 0) ?? null, getNamedItem: one, getNamedItemNS: (ns, n) => one(n), setNamedItem: set, setNamedItemNS: set, removeNamedItem: (n) => taken(el, n), removeNamedItemNS: (ns, n) => taken(el, n) });
      givenOut.set(el, map);
      return map;
    });
    value(E, 'getAttributeNode', function (n) { return this.hasAttribute(n) ? attrOf(this, String(n).toLowerCase()) : null; });
    value(E, 'getAttributeNodeNS', function (ns, n) { return this.getAttributeNode(n); });
    value(E, 'setAttributeNode', function (a) {
      if (a._el && a._el !== this) throw new DOMException("Failed to execute 'setAttributeNode' on 'Element': The node provided is an attribute node that is already an attribute of another Element; attribute nodes must be explicitly cloned.", 'InUseAttributeError');
      if (a._el === this) return a;
      const v = a.value, old = this.hasAttribute(a.name) ? forget(this, a.name) : null;
      this.setAttribute(a.name, v);
      let all = attrs.get(this);
      if (!all) attrs.set(this, all = new Map());
      all.set(a.name, a);
      a._el = this;
      return old;
    });
    value(E, 'setAttributeNodeNS', function (a) { return this.setAttributeNode(a); });
    value(E, 'removeAttributeNode', function (a) {
      if (!a || !this.hasAttribute(a.name)) throw new DOMException("Failed to execute 'removeAttributeNode' on 'Element': The node provided is owned by another element.", 'NotFoundError');
      return forget(this, a.name);
    });
    value(D, 'createAttribute', function (n) {
      n = String(n);
      if (!/^[^\s"'<>/=\0]+$/.test(n)) throw new DOMException(`Failed to execute 'createAttribute' on 'Document': The localName provided ('${n}') contains an invalid character.`, 'InvalidCharacterError');
      return attr(n.toLowerCase(), null);
    });
    value(D, 'createAttributeNS', function (ns, n) { return attr(String(n), null); });

    for (const k of ['querySelector', 'querySelectorAll', 'getElementById', 'getElementsByTagName', 'getElementsByClassName', 'getElementsByName', 'createElement', 'importNode']) {
      const native_ = D[k];
      if (typeof native_ === 'function') value(D, k, { [k](...a) { return this !== document && Object.prototype.hasOwnProperty.call(this, k) && this[k] !== D[k] ? this[k](...a) : native_.apply(this, a); } }[k]);
    }
    value(D, 'getElementsByTagNameNS', function (ns, name) {
      const all = Array.from(this.getElementsByTagName(name === '*' ? '*' : String(name)));
      return listOf(ns === '*' ? all : all.filter((e) => e.namespaceURI === (ns || null)));
    });
    value(E, 'getElementsByTagNameNS', D.getElementsByTagNameNS);
    value(D, 'createCDATASection', () => { throw new DOMException("Failed to execute 'createCDATASection' on 'Document': This operation is not supported for HTML documents.", 'NotSupportedError'); });

    for (const [k, name] of [['ariaLabel', 'aria-label'], ['ariaHidden', 'aria-hidden'], ['ariaExpanded', 'aria-expanded'], ['ariaDisabled', 'aria-disabled'], ['ariaChecked', 'aria-checked'], ['ariaSelected', 'aria-selected'],
      ['ariaPressed', 'aria-pressed'], ['ariaCurrent', 'aria-current'], ['ariaBusy', 'aria-busy'], ['ariaLive', 'aria-live'], ['ariaAtomic', 'aria-atomic'], ['ariaModal', 'aria-modal'], ['ariaHasPopup', 'aria-haspopup'],
      ['ariaInvalid', 'aria-invalid'], ['ariaLevel', 'aria-level'], ['ariaOrientation', 'aria-orientation'], ['ariaReadOnly', 'aria-readonly'], ['ariaRequired', 'aria-required'], ['ariaRoleDescription', 'aria-roledescription'],
      ['ariaDescription', 'aria-description'], ['ariaPlaceholder', 'aria-placeholder'], ['ariaValueMin', 'aria-valuemin'], ['ariaValueMax', 'aria-valuemax'], ['ariaValueNow', 'aria-valuenow'], ['ariaValueText', 'aria-valuetext'],
      ['ariaColCount', 'aria-colcount'], ['ariaColIndex', 'aria-colindex'], ['ariaColSpan', 'aria-colspan'], ['ariaRowCount', 'aria-rowcount'], ['ariaRowIndex', 'aria-rowindex'], ['ariaRowSpan', 'aria-rowspan'],
      ['ariaPosInSet', 'aria-posinset'], ['ariaSetSize', 'aria-setsize'], ['ariaSort', 'aria-sort'], ['ariaAutoComplete', 'aria-autocomplete'], ['ariaMultiLine', 'aria-multiline'], ['ariaMultiSelectable', 'aria-multiselectable'],
      ['ariaKeyShortcuts', 'aria-keyshortcuts'], ['role', 'role']]) {
      define(E, k, function () { return this.getAttribute(name); }, function (v) { if (v === null || v === undefined) this.removeAttribute(name); else this.setAttribute(name, String(v)); });
    }
    const tokens = (p, k, name) => { if (p) define(p, k, function () { return new DOMTokenList(this, name); }, function (v) { this.setAttribute(name, toStr(v)); }); };
    tokens(E, 'part', 'part');
    for (const n of ['HTMLAnchorElement', 'HTMLAreaElement', 'HTMLLinkElement', 'HTMLFormElement']) tokens(proto(n), 'relList', 'rel');
    for (const k of ['entries', 'keys', 'values']) value(DOMTokenList.prototype, k, function () { return this._get()[k](); });
    value(DOMTokenList.prototype, 'supports', function (t) {
      if (this._attr !== 'rel') throw new TypeError("Failed to execute 'supports' on 'DOMTokenList': DOMTokenList has no supported tokens.");
      return this._el.localName === 'link' ? /^(stylesheet|preload|modulepreload|icon)$/i.test(t) : /^(noopener|noreferrer|opener)$/i.test(t);
    });
    value(E, 'checkVisibility', function (o = {}) {
      if (!this.isConnected) return false;
      for (let e = this; e; e = e.parentElement) {
        const c = G.getComputedStyle(e);
        if (c.display === 'none' || ((o.opacityProperty || o.checkOpacity) && c.opacity === '0')) return false;
        if (e === this && (o.visibilityProperty || o.checkVisibilityCSS) && c.visibility !== 'visible') return false;
      }
      return true;
    });
    value(E, 'getHTML', function (o = {}) {
      const roots = (el) => o.serializableShadowRoots || (o.shadowRoots || []).includes(el.shadowRoot);
      return this.shadowRoot && roots(this) ? `<template shadowrootmode="${this.shadowRoot.mode}">${this.shadowRoot.innerHTML}</template>${this.innerHTML}` : this.innerHTML;
    });
    value(E, 'setHTMLUnsafe', function (html) { this.innerHTML = toStr(html); });
    value(E, 'scrollIntoViewIfNeeded', function (center = true) {
      const r = this.getBoundingClientRect();
      if (r.top < 0 || r.bottom > G.innerHeight || r.left < 0 || r.right > G.innerWidth) this.scrollIntoView({ block: center ? 'center' : 'nearest', inline: center ? 'center' : 'nearest' });
    });
    // Web Animations: element.animate(). Their time is kept here; what they show is drawn natively (native.animate).
    let animationIds = 0;
    const running = new Set(), kebab = (k) => (k === 'cssFloat' ? 'float' : k === 'cssOffset' ? 'offset' : k.startsWith('--') ? k : k.replace(/[A-Z]/g, (c) => '-' + c.toLowerCase()));
    const frameList = (given) => {
      if (given === null || given === undefined) return [];
      if (typeof given[Symbol.iterator] === 'function') return [...given].map((f) => { const o = {}; for (const k in f) o[k] = k === 'offset' ? f[k] : String(f[k]); return o; });
      const by = {}, out = [];
      for (const k of Object.keys(given)) by[k] = Array.isArray(given[k]) ? given[k] : [given[k]];
      for (const k of Object.keys(by)) {
        if (k === 'offset' || k === 'easing' || k === 'composite') continue;
        by[k].forEach((v, i, all) => {
          const offset = by.offset && by.offset[i] != null ? by.offset[i] : all.length === 1 ? 1 : i / (all.length - 1);
          let f = out.find((x) => x.offset === offset);
          if (!f) out.push(f = { offset, easing: by.easing ? by.easing[i % by.easing.length] : 'linear' });
          f[k] = String(v);
        });
      }
      return out.sort((a, b) => a.offset - b.offset);
    };
    const spread = (frames) => {  // offsets not given: evenly between those that are
      const n = frames.length;
      if (n && frames[n - 1].offset == null) frames[n - 1].offset = 1;
      if (n > 1 && frames[0].offset == null) frames[0].offset = 0;
      for (let i = 1; i < n; i++) {
        if (frames[i].offset != null) continue;
        let j = i; while (frames[j].offset == null) j++;
        for (let k = i; k < j; k++) frames[k].offset = frames[i - 1].offset + (frames[j].offset - frames[i - 1].offset) * (k - i + 1) / (j - i + 1);
      }
      return frames;
    };
    class KeyframeEffect {
      constructor(target, keyframes, options) {
        if (typeof options === 'number') options = { duration: options };
        const o = options || {}, d = o.duration === undefined || o.duration === 'auto' ? 0 : +o.duration;
        if (!(d >= 0)) throw new TypeError(`Failed to execute 'animate' on 'Element': duration must be non-negative or auto`);
        this.target = target; this.composite = o.composite || 'replace'; this.pseudoElement = o.pseudoElement || null;
        value(this, '_frames', spread(frameList(keyframes)));
        value(this, '_t', { delay: +o.delay || 0, endDelay: +o.endDelay || 0, fill: o.fill || 'auto', iterationStart: 0, iterations: o.iterations === undefined ? 1 : +o.iterations, duration: d, direction: o.direction || 'normal', easing: o.easing || 'linear' });
      }
      getTiming() { return { ...this._t }; }
      getComputedTiming() { const t = this._t, a = t.duration * t.iterations || 0; return { ...t, fill: t.fill === 'auto' ? 'none' : t.fill, activeDuration: a, endTime: Math.max(0, t.delay + a + t.endDelay) }; }
      updateTiming(t) { Object.assign(this._t, t); if (this._of) this._of._show(); }
      getKeyframes() { return this._frames.map((f) => ({ composite: 'auto', easing: 'linear', computedOffset: f.offset, ...f })); }
      setKeyframes(k) { this._frames = spread(frameList(k)); if (this._of) this._of._show(); }
    }
    class Animation extends EventTarget {
      constructor(effect = null, timeline = document.timeline) {
        super();
        this.id = ''; this.effect = effect; this.timeline = timeline; this.onfinish = this.oncancel = this.onremove = null; this.replaceState = 'active'; this.pending = false;
        for (const [k, v] of [['_n', ++animationIds], ['_rate', 1], ['_at', null], ['_since', 0], ['_state', 'idle'], ['_timer', 0]]) value(this, k, v);
        if (effect) value(effect, '_of', this);
        this._promise();
      }
      _promise() { let ok, no; const p = new Promise((a, b) => { ok = a; no = b; }); p.catch(() => {}); value(this, 'finished', p); value(this, '_ok', ok); value(this, '_no', no); }
      get ready() { return Promise.resolve(this); }
      get playState() { return this._state; }
      get playbackRate() { return this._rate; }
      set playbackRate(r) { const at = this.currentTime; this._rate = +r; if (at !== null) this.currentTime = at; }
      updatePlaybackRate(r) { this.playbackRate = r; }
      get startTime() { return this._state === 'running' ? this._since : null; }
      set startTime(v) { if (v !== null) this.currentTime = (native.now() - v) * this._rate; }
      get currentTime() { return this._state === 'running' ? this._at + (native.now() - this._since) * this._rate : this._at; }
      set currentTime(v) { if (v === null) return; this._at = +v; this._since = native.now(); if (this._state === 'finished') this._go('running'); else if (this._state === 'idle') this._go('paused'); else this._go(this._state); }
      _end() { return this.effect ? this.effect.getComputedTiming().endTime : 0; }
      _go(state) {
        this._state = state; clearTimeout(this._timer);
        if (state === 'running') {
          const left = (this._rate < 0 ? this.currentTime : this._end() - this.currentTime) / Math.abs(this._rate || 1e-9);
          if (left < 2 ** 31) this._timer = setTimeout(() => this._done(), Math.max(0, left));
        }
        if (state === 'idle') running.delete(this); else running.add(this);
        this._show();
      }
      _show() {
        const e = this.effect, el = e && e.target;
        if (!(el instanceof Element) || e.pseudoElement) return;
        const t = e._t, over = this._state === 'finished', keeps = t.fill === 'forwards' || t.fill === 'both';
        if (this._state === 'idle' || (over && !keeps)) { native.animate(el, this._n, null); return; }
        const text = e._frames.map((f) => `${f.offset * 100}%{` + Object.keys(f).filter((k) => k !== 'offset' && k !== 'composite' && k !== 'computedOffset').map((k) => (k === 'easing' ? `animation-timing-function:${f[k]}` : `${kebab(k)}:${f[k]}`)).join(';') + '}').join('');
        const back = this._rate < 0, r = Math.abs(this._rate) || 1e-9, flip = { normal: 'reverse', reverse: 'normal', alternate: 'alternate-reverse', 'alternate-reverse': 'alternate' };
        const twice = t.duration * 2, ends = this._end() < Infinity;  // (an endless one backwards: the same place in its rounds)
        const at = !back ? this.currentTime : ends ? this._end() - this.currentTime : twice - (this.currentTime - t.delay) % twice + t.delay;
        native.animate(el, this._n, text, [t.duration / r, t.delay / r, t.easing, t.iterations, back ? flip[t.direction] || 'reverse' : t.direction, t.fill === 'auto' ? 'none' : t.fill], at / r, this._state !== 'running' && !over);
      }
      _done() {
        if (this._state === 'finished') return;
        this._at = this._rate < 0 ? 0 : this._end(); this._go('finished');
        if (!/^(forwards|both)$/.test(this.effect ? this.effect._t.fill : '')) running.delete(this);
        this._ok(this);
        queueMicrotask(() => this._tell('finish'));
      }
      _tell(type) { const ev = new Event(type); ev.currentTime = this._at; ev.timelineTime = native.now(); dispatch(this, ev); }
      play() {
        if (this._state === 'running') return;
        if (this._state === 'finished') { this._promise(); this._at = null; }
        if (this._at === null || this._at < 0 || (this._rate < 0 ? this._at === 0 : this._at >= this._end())) this._at = this._rate < 0 ? this._end() : 0;
        this._since = native.now(); this._go('running');
      }
      pause() { if (this._state === 'paused') return; this._at = this.currentTime || 0; this._go('paused'); }
      finish() { this._done(); }
      cancel() { if (this._state === 'idle') return; this._at = null; this._go('idle'); this._no(new DOMException('The user aborted a request.', 'AbortError')); this._promise(); this._tell('cancel'); }
      reverse() { const at = this.currentTime; this._rate = -this._rate; if (this._state === 'finished') this._promise(); this._at = at === null ? (this._rate < 0 ? this._end() : 0) : Math.min(at, this._end()); this._since = native.now(); this._go('running'); }
      commitStyles() { const el = this.effect && this.effect.target; if (!el) return; const c = getComputedStyle(el); for (const f of this.effect._frames) for (const k of Object.keys(f)) if (!/^(offset|easing|composite|computedOffset)$/.test(k)) el.style.setProperty(kebab(k), c.getPropertyValue(kebab(k))); }
      persist() { this.replaceState = 'persisted'; }
    }
    W('KeyframeEffect', KeyframeEffect); W('Animation', Animation);
    define(D, 'timeline', () => ({ get currentTime() { return native.now(); } }));
    value(E, 'animate', function animate(keyframes, options) {
      const a = new Animation(new KeyframeEffect(this, keyframes, options)); a.id = options && typeof options === 'object' && options.id || '';
      a.play();
      return a;
    });
    value(E, 'getAnimations', function (o) { return [...running].filter((a) => a.effect && (a.effect.target === this || (o && o.subtree && this.contains(a.effect.target)))); });
    value(D, 'getAnimations', () => [...running]);
    if (D.caretRangeFromPoint) {
      class CaretPosition { constructor() { illegal(); } getClientRect() { const r = document.createRange(); r.setStart(this.offsetNode, this.offset); return r.getBoundingClientRect(); } }
      W('CaretPosition', CaretPosition);
      value(D, 'caretPositionFromPoint', function (x, y) {
        const r = this.caretRangeFromPoint(x, y);
        return r ? Object.assign(Object.create(CaretPosition.prototype), { offsetNode: r.startContainer, offset: r.startOffset }) : null;
      });
    }
    // Called once per picture that is new since the last call, as far as the element's time tells.
    const video = proto('HTMLVideoElement');
    if (video) {
      const waiting = new Map();
      let id = 0;
      value(video, 'requestVideoFrameCallback', function requestVideoFrameCallback(fn) {
        const me = ++id, el = this, since = el.currentTime;
        const look = () => {
          if (!waiting.has(me)) return;
          if (el.currentTime === since || el.readyState < 2) { waiting.set(me, G.requestAnimationFrame(look)); return; }
          waiting.delete(me);
          const now = native.now(), q = el.getVideoPlaybackQuality ? el.getVideoPlaybackQuality().totalVideoFrames : 0;
          fn(now, { presentationTime: now, expectedDisplayTime: now, width: el.videoWidth, height: el.videoHeight, mediaTime: el.currentTime, presentedFrames: q });
        };
        waiting.set(me, G.requestAnimationFrame(look));
        return me;
      });
      value(video, 'cancelVideoFrameCallback', function cancelVideoFrameCallback(me) { if (waiting.has(me)) { G.cancelAnimationFrame(waiting.get(me)); waiting.delete(me); } });
    }

    // scheduler: tasks by priority, one per turn of the event loop
    const queues = { 'user-blocking': [], 'user-visible': [], background: [] };
    const next = () => { for (const k in queues) if (queues[k].length) return queues[k].shift(); return null; };
    class Scheduler {
      constructor() { illegal(); }
      postTask(fn, o = {}) {
        return new Promise((done, failed) => {
          const signal = o.signal, abort = () => failed(signal.reason);
          if (signal && signal.aborted) { abort(); return; }
          const task = () => { if (signal && signal.aborted) return; try { done(fn()); } catch (e) { failed(e); } };
          if (signal) signal.addEventListener('abort', abort);
          G.setTimeout(() => { (queues[o.priority] || queues['user-visible']).push(task); G.setTimeout(() => { const t = next(); if (t) t(); }, 0); }, +o.delay || 0);
        });
      }
      yield() { return this.postTask(() => {}, { priority: 'user-blocking' }); }
    }
    W('Scheduler', Scheduler); W('scheduler', Object.create(Scheduler.prototype));

    // navigator.locks among this page's own scripts
    const held = new Map(), queued = [];
    class LockManager {
      constructor() { illegal(); }
      request(name, o, fn) {
        if (typeof o === 'function') { fn = o; o = {}; }
        name = String(name);
        const mode = o.mode || 'exclusive', free = () => { const h = held.get(name); return !h || !h.length || (mode === 'shared' && h.every((l) => l.mode === 'shared')); };
        return new Promise((done, failed) => {
          const want = { name, mode, free, start: async () => {
            const lock = { name, mode };
            held.set(name, (held.get(name) || []).concat(lock));
            try { done(await fn(lock)); } catch (e) { failed(e); }
            held.set(name, held.get(name).filter((l) => l !== lock));
            for (let i = 0; i < queued.length;) {
              if (queued[i].free() && !queued.slice(0, i).some((q) => q.name === queued[i].name)) queued.splice(i, 1)[0].start(); else ++i;
            }
          } };
          if (o.signal) {
            if (o.signal.aborted) { failed(o.signal.reason); return; }
            o.signal.addEventListener('abort', () => { const i = queued.indexOf(want); if (i >= 0) { queued.splice(i, 1); failed(o.signal.reason); } });
          }
          if (free() && !queued.some((q) => q.name === name)) want.start();
          else if (o.ifAvailable) Promise.resolve().then(() => fn(null)).then(done, failed);
          else queued.push(want);
        });
      }
      query() { return Promise.resolve({ held: [...held.values()].flat().map((l) => ({ ...l })), pending: queued.map((q) => ({ name: q.name, mode: q.mode })) }); }
    }
    W('LockManager', LockManager);
    if (!navigator.locks) navigator.locks = Object.create(LockManager.prototype);
    if (G.crossOriginIsolated === undefined) W('crossOriginIsolated', false);

    // XPath 1.0
    class XPathResult {
      constructor() { illegal(); }
      get snapshotLength() { return this._nodes(6, 7).length; }
      snapshotItem(i) { return this._nodes(6, 7)[i] || null; }
      iterateNext() { const l = this._nodes(4, 5); return l[this._at++] || null; }
      get singleNodeValue() { return this._nodes(8, 9)[0] || null; }
      get numberValue() { return this._value(1); }
      get stringValue() { return this._value(2); }
      get booleanValue() { return this._value(3); }
      get invalidIteratorState() { return false; }
      _nodes(a, b) { if (this.resultType !== a && this.resultType !== b) throw new TypeError('The result type is not a node set of that kind.'); return this._v; }
      _value(t) { if (this.resultType !== t) throw new TypeError('The result type is another.'); return this._v; }
    }
    ['ANY_TYPE', 'NUMBER_TYPE', 'STRING_TYPE', 'BOOLEAN_TYPE', 'UNORDERED_NODE_ITERATOR_TYPE', 'ORDERED_NODE_ITERATOR_TYPE', 'UNORDERED_NODE_SNAPSHOT_TYPE', 'ORDERED_NODE_SNAPSHOT_TYPE', 'ANY_UNORDERED_NODE_TYPE', 'FIRST_ORDERED_NODE_TYPE']
      .forEach((k, i) => { for (const o of [XPathResult, XPathResult.prototype]) Object.defineProperty(o, k, { value: i, enumerable: true }); });
    const bad = (s) => new DOMException(`Failed to execute 'evaluate' on 'Document': The string '${s}' is not a valid XPath expression.`, 'SyntaxError');
    const text = (n) => (n.nodeType === 2 ? n.value : n.nodeType === 9 ? n.documentElement.textContent : toStr(n.textContent));
    const str = (v) => (Array.isArray(v) ? (v.length ? text(v[0]) : '') : typeof v === 'number' && Object.is(v, -0) ? '0' : String(v));
    const num = (v) => { if (typeof v === 'number') return v; if (typeof v === 'boolean') return +v; const s = str(v).trim(); return /^-?(\d+(\.\d*)?|\.\d+)$/.test(s) ? Number(s) : NaN; };
    const bool = (v) => (Array.isArray(v) ? v.length > 0 : !!v);
    const inOrder = (l) => { const u = [...new Set(l)]; return u.length < 2 ? u : u.sort((a, b) => { const x = a._el || a, y = b._el || b; if (x === y) return a === x ? -1 : b === y ? 1 : 0; return x.compareDocumentPosition(y) & 4 ? -1 : 1; }); };
    const under = (n, out) => { for (let c = n.firstChild; c; c = c.nextSibling) { out.push(c); under(c, out); } return out; };
    const up = (n) => n._el || n.parentNode;
    const following = (n) => { const out = []; for (let p = n._el || n; p; p = p.parentNode) for (let s = p.nextSibling; s; s = s.nextSibling) { out.push(s); under(s, out); } return out; };
    const preceding = (n) => { const out = []; for (let p = n._el || n; p; p = p.parentNode) for (let s = p.previousSibling; s; s = s.previousSibling) out.push(...under(s, [s]).reverse()); return out; };
    const axes = {
      child: (n) => Array.from(n.childNodes || []), descendant: (n) => under(n, []), 'descendant-or-self': (n) => under(n, [n]), self: (n) => [n], parent: (n) => (up(n) ? [up(n)] : []),
      ancestor: (n) => { const out = []; for (let p = up(n); p; p = p.parentNode) out.push(p); return out; }, 'ancestor-or-self': (n) => [n].concat(axes.ancestor(n)),
      'following-sibling': (n) => { const out = []; for (let s = n._el ? null : n.nextSibling; s; s = s.nextSibling) out.push(s); return out; },
      'preceding-sibling': (n) => { const out = []; for (let s = n._el ? null : n.previousSibling; s; s = s.previousSibling) out.push(s); return out; },
      following, preceding, attribute: (n) => (n.nodeType === 1 ? Array.from(n.attributes) : []), namespace: () => [],
    };
    const calls = {
      last: (c) => c.size, position: (c) => c.pos, count: (c, l) => l.length, id: (c, v) => (Array.isArray(v) ? v.map(text) : [str(v)]).join(' ').split(/\s+/).map((i) => i && c.doc.getElementById(i)).filter(Boolean),
      'local-name': (c, l = [c.node]) => (l[0] ? l[0].localName || '' : ''), name: (c, l = [c.node]) => (l[0] && l[0].nodeType < 3 ? l[0].localName || l[0].name : ''), 'namespace-uri': (c, l = [c.node]) => (l[0] && l[0].namespaceURI) || '',
      string: (c, v = [c.node]) => str(v), concat: (c, ...a) => a.map(str).join(''), 'starts-with': (c, a, b) => str(a).startsWith(str(b)), contains: (c, a, b) => str(a).includes(str(b)),
      'substring-before': (c, a, b) => { const i = str(a).indexOf(str(b)); return i < 0 ? '' : str(a).slice(0, i); }, 'substring-after': (c, a, b) => { const i = str(a).indexOf(str(b)); return i < 0 ? '' : str(a).slice(i + str(b).length); },
      substring: (c, s, from, n) => { const a = Math.round(num(from)), z = n === undefined ? Infinity : a + Math.round(num(n)); return [...str(s)].filter((x, i) => i + 1 >= a && i + 1 < z).join(''); },
      'string-length': (c, v = [c.node]) => [...str(v)].length, 'normalize-space': (c, v = [c.node]) => str(v).replace(/[ \t\r\n]+/g, ' ').replace(/^ | $/g, ''),
      translate: (c, s, a, b) => { const x = [...str(a)], y = [...str(b)]; return [...str(s)].map((k) => { const i = x.indexOf(k); return i < 0 ? k : y[i] || ''; }).join(''); },
      boolean: (c, v) => bool(v), not: (c, v) => !bool(v), true: () => true, false: () => false, lang: () => false, number: (c, v = [c.node]) => num(v), sum: (c, l) => l.reduce((a, n) => a + num([n]), 0),
      floor: (c, v) => Math.floor(num(v)), ceiling: (c, v) => Math.ceil(num(v)), round: (c, v) => Math.round(num(v)),
    };
    const compare = (op, a, b) => {
      const one = (x, y) => { switch (op) { case '=': return x === y; case '!=': return x !== y; case '<': return num(x) < num(y); case '<=': return num(x) <= num(y); case '>': return num(x) > num(y); default: return num(x) >= num(y); } };
      const A = Array.isArray(a), B = Array.isArray(b);
      if (typeof a === 'boolean' || typeof b === 'boolean') return one(bool(a), bool(b));
      if (A && B) { const all = b.map(text); return a.some((x) => all.some((y) => one(text(x), y))); }
      if (A) return a.some((x) => one(typeof b === 'number' ? num([x]) : text(x), b));
      if (B) return b.some((y) => one(a, typeof a === 'number' ? num([y]) : text(y)));
      return typeof a === 'number' || typeof b === 'number' ? one(num(a), num(b)) : one(a, b);
    };
    // An expression as a function of its context: { node, pos, size, doc }.
    const compile = (src, resolver) => {
      const toks = [], re = /\s*(?:(\/\/|::|\.\.|!=|<=|>=|[/()[\]@,|+=<>*$-]|\.(?!\d))|(\d+(?:\.\d*)?|\.\d+)|"([^"]*)"|'([^']*)'|([\p{L}_][\p{L}\p{N}_.-]*(?::(?!:)(?:\*|[\p{L}_][\p{L}\p{N}_.-]*))?))\s*/uy;
      for (re.lastIndex = 0; re.lastIndex < src.length;) {
        const m = re.exec(src);
        if (!m) throw bad(src);
        toks.push(m[1] ? { t: m[1] } : m[2] ? { n: Number(m[2]) } : m[5] ? { w: m[5] } : { s: m[3] ?? m[4] });
      }
      let i = 0;
      const is = (t) => toks[i] && toks[i].t === t, take = (t) => (is(t) ? (++i, true) : false), need = (t) => { if (!take(t)) throw bad(src); };
      const word = (...w) => toks[i] && w.includes(toks[i].w) && toks[i++].w;
      const left = (sub, ops) => () => { let a = sub(); for (let op; (op = ops()) !== undefined;) { const l = a, r = sub(), f = op; a = (c) => f(l, r, c); } return a; };
      const sign = (map) => () => { const k = toks[i] && toks[i].t; if (k && map[k]) { ++i; return map[k]; } return undefined; };
      const named = (map) => () => { const k = toks[i] && toks[i].w; if (k && map[k]) { ++i; return map[k]; } return toks[i] && toks[i].t === '*' && map['*'] ? (++i, map['*']) : undefined; };
      const cmp = (op) => (l, r, c) => compare(op, l(c), r(c));
      const test = () => {
        if (take('*')) return (n, axis) => (axis === 'attribute' ? n.nodeType === 2 : n.nodeType === 1);
        const w = toks[i] && toks[i].w;
        if (!w) throw bad(src);
        ++i;
        if (is('(') && /^(node|text|comment|processing-instruction)$/.test(w)) {
          ++i;
          if (toks[i] && toks[i].s !== undefined) ++i;
          need(')');
          const type = { text: 3, comment: 8, 'processing-instruction': 7 }[w];
          return (n) => !type || n.nodeType === type || (type === 3 && n.nodeType === 4);
        }
        const colon = w.indexOf(':'), prefix = colon < 0 ? null : w.slice(0, colon), local = w.slice(colon + 1);
        const ns = prefix === null ? null : resolver ? (typeof resolver === 'function' ? resolver(prefix) : resolver.lookupNamespaceURI(prefix)) : null;
        if (prefix !== null && !ns) throw new DOMException(`The prefix '${prefix}' is not known.`, 'NamespaceError');
        return (n, axis) => {
          if (n.nodeType !== (axis === 'attribute' ? 2 : 1)) return false;
          const html = !(n instanceof XmlNode) && prefix === null;
          return (local === '*' || (html ? n.localName.toLowerCase() === local.toLowerCase() : n.localName === local)) && (prefix === null || n.namespaceURI === ns);
        };
      };
      const predicates = () => { const out = []; while (take('[')) { out.push(expr()); need(']'); } return out; };
      const filter = (list, preds, c) => preds.reduce((l, p) => l.filter((node, k) => { const v = p({ node, pos: k + 1, size: l.length, doc: c.doc }); return typeof v === 'number' ? v === k + 1 : bool(v); }), list);
      const step = () => {
        if (take('..')) return { axis: 'parent', test: () => true, preds: [] };
        if (take('.')) return { axis: 'self', test: () => true, preds: [] };
        let axis = 'child';
        if (take('@')) axis = 'attribute';
        else if (toks[i + 1] && toks[i + 1].t === '::') { axis = toks[i].w; i += 2; if (!axes[axis]) throw bad(src); }
        return { axis, test: test(), preds: predicates() };
      };
      const any = { axis: 'descendant-or-self', test: () => true, preds: [] };
      const steps = (list) => { list.push(step()); while (is('/') || is('//')) { if (toks[i++].t === '//') list.push(any); list.push(step()); } return list; };
      const walk = (from, list, c) => list.reduce((nodes, s) => {
        const out = nodes.flatMap((n) => filter(axes[s.axis](n).filter((x) => s.test(x, s.axis)), s.preds, c));
        return nodes.length > 1 || /^(anc|pre)/.test(s.axis) ? inOrder(out) : out;
      }, from);
      const starts = () => toks[i] && (toks[i].w !== undefined || ['.', '..', '@', '*'].includes(toks[i].t));
      const path = () => {
        const t = toks[i];
        if (!t) throw bad(src);
        if (is('/') || is('//')) {
          const deep = toks[i++].t === '//', list = deep ? steps([any]) : starts() ? steps([]) : [];
          return (c) => walk([c.node.nodeType === 9 ? c.node : (c.node._el || c.node).getRootNode()], list, c);
        }
        let first = null;
        if (take('(')) { first = expr(); need(')'); }
        else if (t.s !== undefined) { ++i; first = () => t.s; }
        else if (t.n !== undefined) { ++i; first = () => t.n; }
        else if (t.w && toks[i + 1] && toks[i + 1].t === '(' && !/^(node|text|comment|processing-instruction)$/.test(t.w)) {
          const f = calls[t.w], args = [];
          if (!f) throw bad(src);
          i += 2;
          if (!is(')')) do args.push(expr()); while (take(','));
          need(')');
          first = (c) => f(c, ...args.map((a) => a(c)));
        }
        if (!first) { const list = steps([]); return (c) => walk([c.node], list, c); }
        const preds = predicates(), rest = is('/') || is('//') ? (toks[i++].t === '//' ? steps([any]) : steps([])) : [];
        if (!preds.length && !rest.length) return first;
        return (c) => walk(filter(first(c), preds, c), rest, c);
      };
      const union = left(path, sign({ '|': (l, r, c) => inOrder(l(c).concat(r(c))) }));
      const unary = () => { let neg = false, some = false; while (take('-')) { neg = !neg; some = true; } const e = union(); return some ? (c) => (neg ? -num(e(c)) : num(e(c))) : e; };
      const times = left(unary, named({ '*': (l, r, c) => num(l(c)) * num(r(c)), div: (l, r, c) => num(l(c)) / num(r(c)), mod: (l, r, c) => num(l(c)) % num(r(c)) }));
      const plus = left(times, sign({ '+': (l, r, c) => num(l(c)) + num(r(c)), '-': (l, r, c) => num(l(c)) - num(r(c)) }));
      const order = left(plus, sign({ '<': cmp('<'), '<=': cmp('<='), '>': cmp('>'), '>=': cmp('>=') }));
      const equal = left(order, sign({ '=': cmp('='), '!=': cmp('!=') }));
      const and = left(equal, () => (word('and') ? (l, r, c) => bool(l(c)) && bool(r(c)) : undefined));
      const or = left(and, () => (word('or') ? (l, r, c) => bool(l(c)) || bool(r(c)) : undefined));
      const expr = () => or();
      const e = expr();
      if (i < toks.length) throw bad(src);
      return e;
    };
    const evaluate = (e, node, type) => {
      const v = e({ node, pos: 1, size: 1, doc: node.nodeType === 9 ? node : node.ownerDocument || document }), r = Object.create(XPathResult.prototype);
      type = type || (Array.isArray(v) ? 4 : typeof v === 'number' ? 1 : typeof v === 'string' ? 2 : 3);
      if (type > 3 && !Array.isArray(v)) throw new TypeError("Failed to execute 'evaluate' on 'Document': The result is not a node set, and therefore cannot be converted to the desired type.");
      value(r, '_v', type === 1 ? num(v) : type === 2 ? str(v) : type === 3 ? bool(v) : v);
      value(r, '_at', 0);
      Object.defineProperty(r, 'resultType', { value: type, enumerable: true });
      return r;
    };
    class XPathExpression { constructor() { illegal(); } evaluate(node, type = 0) { return evaluate(this._e, node, type); } }
    const evaluator = {
      createExpression(src, resolver = null) { const x = Object.create(XPathExpression.prototype); value(x, '_e', compile(String(src), resolver)); return x; },
      createNSResolver: (node) => node,
      evaluate: (src, node, resolver = null, type = 0) => evaluate(compile(String(src), resolver), node, type),
    };
    class XPathEvaluator {}
    for (const k in evaluator) for (const o of [D, XPathEvaluator.prototype, XmlDocument.prototype]) value(o, k, evaluator[k]);
    W('XPathResult', XPathResult); W('XPathExpression', XPathExpression); W('XPathEvaluator', XPathEvaluator);
  }

  arity('EventTarget', EventTarget.prototype, 'addEventListener:2 removeEventListener:2 dispatchEvent:1');
  arity('Window', G, 'postMessage:1 setTimeout:1 setInterval:1 requestAnimationFrame:1 cancelAnimationFrame:1 requestIdleCallback:1 cancelIdleCallback:1 atob:1 btoa:1 queueMicrotask:1 structuredClone:1 getComputedStyle:1 matchMedia:1 clearTimeout:0 clearInterval:0 getSelection:0 scrollTo:0 scroll:0 scrollBy:0');
  arity('Element', E, 'getAttribute:1 setAttribute:2 removeAttribute:1 hasAttribute:1 getAttributeNS:2 setAttributeNS:3 removeAttributeNS:2 hasAttributeNS:2 toggleAttribute:1 querySelector:1 querySelectorAll:1 matches:1 closest:1 insertAdjacentHTML:2 insertAdjacentElement:2 insertAdjacentText:2 getElementsByTagName:1 getElementsByTagNameNS:2 getElementsByClassName:1 animate:1 attachShadow:1 setPointerCapture:1 releasePointerCapture:1 hasPointerCapture:1 getBoundingClientRect:0 getClientRects:0 hasAttributes:0 getAttributeNames:0');
  arity('Node', Node.prototype, 'appendChild:1 insertBefore:2 removeChild:1 replaceChild:2 contains:1 compareDocumentPosition:1 isEqualNode:1 isSameNode:1 lookupNamespaceURI:1 lookupPrefix:1 isDefaultNamespace:1 cloneNode:0 normalize:0 hasChildNodes:0');
  arity('Document', D, 'createElement:1 createElementNS:2 createTextNode:1 createComment:1 createAttribute:1 createEvent:1 createTreeWalker:1 createNodeIterator:1 getElementById:1 getElementsByName:1 querySelector:1 querySelectorAll:1 getElementsByTagName:1 getElementsByClassName:1 importNode:1 adoptNode:1 elementFromPoint:2 elementsFromPoint:2 caretRangeFromPoint:0 execCommand:1 queryCommandSupported:1 createDocumentFragment:0 createRange:0 hasFocus:0 write:0 writeln:0');
  arity('Storage', G.Storage && G.Storage.prototype, 'getItem:1 setItem:2 removeItem:1 key:1 clear:0');
  arity('Performance', G.performance, 'mark:1 measure:1 getEntriesByType:1 getEntriesByName:1 now:0');
  arity('Navigator', G.navigator, 'sendBeacon:1 vibrate:1 registerProtocolHandler:2 javaEnabled:0');
  arity('History', G.history, 'pushState:2 replaceState:2 go:0 back:0 forward:0');
  arity('Crypto', G.crypto, 'getRandomValues:1 randomUUID:0');
  arity('URLSearchParams', URLSearchParams.prototype, 'append:2 delete:1 get:1 getAll:1 has:1 set:2 forEach:1');
  arity('Headers', Headers.prototype, 'append:2 delete:1 get:1 has:1 set:2 forEach:1');
  arity('FormData', G.FormData && G.FormData.prototype, 'append:2 delete:1 get:1 getAll:1 has:1 set:2 forEach:1');
  arity('XMLHttpRequest', G.XMLHttpRequest && G.XMLHttpRequest.prototype, 'open:2 setRequestHeader:2 getResponseHeader:1 overrideMimeType:1 send:0 abort:0 getAllResponseHeaders:0');
  arity('DOMTokenList', G.DOMTokenList && G.DOMTokenList.prototype, 'contains:1 item:1 replace:2 toggle:1 supports:1 forEach:1 add:0 remove:0');

  // What a pointer does (Page::pointer_move, _down, _up), at (x, y) in this document's viewport and
  // (sx, sy) in the window, on el.
  let hovered = null, pressed = null, buttons = 0, lastX = 0, lastY = 0, pointerCancelled = false;
  const ancestors = (n) => { const all = []; for (; n; n = n.parentNode || shadowInfo.get(n)?.host) if (n.nodeType === 1) all.push(n); return all; };
  let byRemote = false;
  function pointer(what, el, x, y, sx, sy) {
    const base = () => ({ bubbles: true, cancelable: true, composed: true, view: G, clientX: x, clientY: y, screenX: sx, screenY: sy,
      buttons, detail: 0 });
    const asPointer = { pointerId: 1, pointerType: 'mouse', isPrimary: true, width: 1, height: 1 };
    const send = (to, name, over) => {
      const flags = /enter|leave/.test(name) ? { bubbles: false, cancelable: false, composed: false } : {};
      const changes = /down|up/.test(name);
      const go = dispatch(to, new PointerEvent('pointer' + name, { ...base(), ...asPointer, button: changes ? 0 : -1, pressure: buttons ? 0.5 : 0, ...flags, ...over }));
      if (name === 'down') pointerCancelled = !go;  // then no mouse events until it is up
      if (pointerCancelled && /down|up|move/.test(name)) return true;
      return dispatch(to, new MouseEvent('mouse' + name, { ...base(), detail: changes ? 1 : 0, ...flags, ...over }));
    };
    if (what === 'leave') el = null;
    if (el !== hovered) {
      const from = hovered && hovered.isConnected ? hovered : null;
      hovered = el;
      const left = ancestors(from), entered = ancestors(el);
      if (from) {
        send(from, 'out', { relatedTarget: el });
        for (const n of left) if (!entered.includes(n)) send(n, 'leave', { relatedTarget: el });
      }
      if (el) {
        send(el, 'over', { relatedTarget: from });
        for (const n of entered.reverse()) if (!left.includes(n)) send(n, 'enter', { relatedTarget: from });
      }
    }
    if (!el) { pressed = null; buttons = 0; return; }
    if (what === 'move') {
      if (x === lastX && y === lastY) return;
      const moved = { movementX: x - lastX, movementY: y - lastY };
      lastX = x; lastY = y;
      send(el, 'move', moved);
      return;
    }
    if (what === 'down') {
      buttons = 1;
      closePopovers(el);
      const modal = layers.length && layers[layers.length - 1].modal ? layers[layers.length - 1].el : null;
      if (modal && el === modal && /^any$/i.test(modal.getAttribute('closedby') || '')) {
        const r = modal.getBoundingClientRect();
        if (x < r.left || x >= r.right || y < r.top || y >= r.bottom) modal.requestClose();
      }
      pressed = { el, opens: null };
      const go = send(el, 'down');
      if (go) {
        let f = el;  // focus moves to what was clicked, as in browsers
        while (f && !focusable(f)) f = f.parentElement;
        if (f && holdsText(f)) {  // the caret goes where the pointer is; by the remote, to the end
          const at = byRemote ? -1 : native.caretAt(f, x, y);
          if (at >= 0 || !field(f).placed) setCaret(f, at >= 0 ? at : rawText(f).length);
          field(f).placed = true;
        }
        focusTo(f || null);
        pressed.opens = el.closest ? el.closest('select') : null;
      }
      return;
    }
    const down = pressed;
    buttons = 0;
    pressed = null;
    send(el, 'up');
    pointerCancelled = false;
    if (!down || !el.isConnected) return;
    const above = ancestors(el), on = ancestors(down.el).find((n) => above.includes(n));  // pressed and released on it
    if (!on) return;
    if (!isDisabled(on)) clickOn(on, new PointerEvent('click', { ...base(), ...asPointer, isPrimary: false, button: 0, detail: 1 }));
    if (down.opens && down.opens.isConnected) openSelect(down.opens);  // its list
  }
  return {
    resize([w, h]) {
      if (native.isTop) screenWidth = w;
      if (w === vw && h === vh) return;
      vw = w; vh = h;
      seenPart = [0, 0, w, h];
      dispatch(G, new Event('resize'));
      dispatch(G.visualViewport, new Event('resize'));
      mediaChanged();
    },
    // After the page was laid out or scrolled: this document's viewport, what is on screen of it.
    laidOut([w, h, x, y, seenW, seenH, scrolled, fonts]) {
      w = Math.round(w); h = Math.round(h);
      seenPart = [x, y, seenW, seenH];
      if (!native.isTop && (w !== vw || h !== vh)) {
        vw = w; vh = h;
        dispatch(G, new Event('resize'));
        mediaChanged();
      }
      if (fonts !== undefined) fontsNow(fonts);
      if (scrolled) {
        dispatch(document, new Event('scroll', { bubbles: true }));
        dispatch(document, new Event('scrollend', { bubbles: true }));
      }
      for (const o of [...resizeObservers]) o._look();
      for (const o of [...intersectionObservers]) o._look();
    },
    init(doc) {
      document = doc;
      value(G, 'document', doc);
    },
    proto: protoFor,
    media: (el, s) => mediaReport(el, s),
    // [element, event, animation or property, seconds, pseudo-element]
    motion([el, type, name, elapsedTime, pseudoElement]) {
      const init = { bubbles: true, cancelable: false, elapsedTime, pseudoElement };
      dispatch(el, type[0] === 't' ? new TransitionEvent(type, { ...init, propertyName: name }) : new AnimationEvent(type, { ...init, animationName: name }));
    },
    slots() {
      Promise.resolve().then(() => {
        const changed = [];
        for (const host of native.slotHosts()) {
          const root = shadowOf.get(host);
          if (!root) continue;
          for (const slot of root.querySelectorAll('slot')) {
            const now = assigned(slot), was = slotted.get(slot) || [];
            if (now.length === was.length && now.every((n, i) => n === was[i])) continue;
            slotted.set(slot, now);
            changed.push(slot);
          }
        }
        for (const slot of changed) dispatch(slot, new Event('slotchange', { bubbles: true }));
      });
    },
    image: (el) => { if (el.localName === 'source') el = el.parentNode.querySelector('img'); if (el) updateImage(el); },  // an <img> with a source was inserted (parsed, innerHTML)
    pointer,
    // The focused element activated by the remote's OK, as a click at its centre (Page::activate).
    click(el, x, y) {
      byRemote = true;
      try { pointer('down', el, x, y, x, y); } finally { byRemote = false; }
      pointer('up', el, x, y, x, y);
    },
    choose: (index) => chooseFromList(index),
    fire(target, type) {
      dispatch(target, new Event(type, { bubbles: false, cancelable: false }));
    },
    // Back (by -1) or forward within this document (the engine set the URL already): popstate, and hashchange when only
    // the fragment differs.
    traverse([oldUrl, by]) {
      historyAt = Math.max(0, Math.min(historyStates.length - 1, historyAt + by));
      const now = native.url();
      dispatch(G, new PopStateEvent('popstate', { state: historyStates[historyAt] }));
      if (oldUrl.replace(/#.*$/, '') === now.replace(/#.*$/, '') && oldUrl !== now) {
        dispatch(G, new HashChangeEvent('hashchange', { oldURL: oldUrl, newURL: now }));
      }
    },
    // The host's remote focus (null: none), and typing into the focused control.
    focus(el) {
      if (!(el === null || focusable(el) || native.elementScroll(el))) return;
      if (el && holdsText(el) && !field(el).placed) { field(el).placed = true; setCaret(el, rawText(el).length); }
      focusTo(el);
    },
    // A remote's key as it is, for pages made for TVs: '+' pressed, '=' held, '-' let go, then its name.
    press(key) {
      const target = focusedEl && focusedEl.isConnected ? focusedEl : document.body || document;
      keyEvent(target, key[0] === '-' ? 'keyup' : 'keydown', key.slice(1), key[0] === '=');
    },
    // Up, Down, OK or Back in a field whose list of suggestions is open (it says so): the page's, if it takes it.
    suggest(name) {
      const el = editable();
      if (!el) return false;
      const box = el.hasAttribute('aria-expanded') ? el : el.closest('[role=combobox][aria-expanded]') || el;
      if (box.hasAttribute('aria-expanded') ? box.getAttribute('aria-expanded') !== 'true' : !el.getAttribute('aria-activedescendant')) return false;
      const took = !keyEvent(el, 'keydown', name);
      keyEvent(focusedEl || el, 'keyup', name);
      return took || (name === 'Escape' && box.getAttribute('aria-expanded') !== 'true');
    },
    // Back closes the dialog or popover on top; false when there is none.
    closeTop() {
      for (const l of layers.slice()) if (!l.el.isConnected || (l.modal && !l.el.open)) dropLayer(l.el);
      const top = layers[layers.length - 1];
      if (!top) return false;
      if (!top.modal) top.el.hidePopover();
      else if (!/^none$/i.test(top.el.getAttribute('closedby') || '')) top.el.requestClose();
      return true;
    },
    // An element was scrolled (scrolling is at once: it has also ended).
    scrolled(el) {
      dispatch(el, new Event('scroll'));
      dispatch(el, new Event('scrollend'));
    },
    // The wheel turned over el; false when the page keeps it for itself.
    wheel(el, x, y, sx, sy, dx, dy) {
      const o = { bubbles: true, cancelable: true, composed: true, view: G, clientX: x, clientY: y, screenX: sx, screenY: sy, deltaX: dx, deltaY: dy, buttons };
      return dispatch(el, new WheelEvent('wheel', o));
    },
    type(text) {
      if (!editable()) return;
      const key = [...text].length === 1 ? text : 'Unidentified';
      if (!keyEvent(focusedEl, 'keydown', key)) return;
      const on = focusedEl;
      if (key !== 'Unidentified' && on && !keyEvent(on, 'keypress', key)) return;
      const el = editable();  // a handler may have moved on to the next field
      if (el) edit(el, 'insertText', text);
      if (focusedEl) keyEvent(focusedEl, 'keyup', key);
    },
    key(name) {
      const target = focusedEl && focusedEl.isConnected ? focusedEl : document.body || document;
      const key = name === 'Clear' ? 'Unidentified' : name;
      const go = keyEvent(target, 'keydown', key), el = go ? editable() : null;
      if (el) {
        const v = rawText(el), c = caretOf(el);
        const move = (to) => { if (to !== c.to || c.from !== c.to) setCaret(el, to); field(el).placed = true; };
        if (name === 'Backspace') { if (c.to) edit(el, 'deleteContentBackward', null, c.from === c.to ? stepOver(v, c.from, -1) : c.from, c.to); }
        else if (name === 'Delete') { if (c.from < v.length) edit(el, 'deleteContentForward', null, c.from, c.from === c.to ? stepOver(v, c.to, 1) : c.to); }
        else if (name === 'Clear') { if (v) edit(el, 'deleteContent', null, 0, v.length); }
        else if (name === 'ArrowLeft') move(c.from === c.to ? stepOver(v, c.from, -1) : c.from);
        else if (name === 'ArrowRight') move(c.from === c.to ? stepOver(v, c.to, 1) : c.to);
        else if (name === 'Home') move(el.localName === 'textarea' ? v.lastIndexOf('\n', c.from - 1) + 1 : 0);
        else if (name === 'End') { const nl = el.localName === 'textarea' ? v.indexOf('\n', c.to) : -1; move(nl < 0 ? v.length : nl); }
        else if (name === 'Enter' && keyEvent(el, 'keypress', 'Enter')) {
          if (el.localName === 'textarea') edit(el, 'insertLineBreak', null);
          else if (dispatch(el, new G.InputEvent('beforeinput', { bubbles: true, cancelable: true, composed: true, inputType: 'insertLineBreak', data: null }))) { changed(el); submitByEnter(el); }
        }
      }
      const up = focusedEl && focusedEl.isConnected ? focusedEl : document.body || document;
      keyEvent(up, 'keyup', key);
    },
    // in a worker, before its script: the worker's global scope in place of the window's
    workerScope() {
      W('postMessage', function (data, transfer) { const p = pack(data, transfer); native.workerReply(p.packed); handOver(p); });
      W('importScripts', (...urls) => { for (const u of urls) native.importScript(toStr(u)); });
      W('close', () => native.workerEnd(-1));
      function WorkerGlobalScope() { illegal(); }
      function DedicatedWorkerGlobalScope() { illegal(); }
      Object.setPrototypeOf(DedicatedWorkerGlobalScope.prototype, WorkerGlobalScope.prototype);
      for (const C of [WorkerGlobalScope, DedicatedWorkerGlobalScope]) Object.defineProperty(C, Symbol.hasInstance, { value: (o) => o === G });
      W('WorkerGlobalScope', WorkerGlobalScope);
      W('DedicatedWorkerGlobalScope', DedicatedWorkerGlobalScope);
      // what a worker does not have; libraries tell where they run by these
      for (const name of ['window', 'document', 'parent', 'top', 'frames', 'opener', 'frameElement', 'alert', 'confirm', 'prompt',
        'print', 'history', 'localStorage', 'sessionStorage', 'customElements', 'getComputedStyle', 'matchMedia', 'getSelection',
        'requestAnimationFrame', 'cancelAnimationFrame', 'scrollTo', 'scrollBy', 'innerWidth', 'innerHeight', 'devicePixelRatio',
        'HTMLElement', 'HTMLVideoElement', 'HTMLMediaElement', 'MediaSource', 'ManagedMediaSource', 'SourceBuffer', 'lwvHost', 'chrome']) {
        try { delete G[name]; } catch (e) { /* not configurable */ }
      }
      W('name', '');
    },
    workerMessage(packed) { const { data, ports } = unpack(packed); dispatch(G, new MessageEvent('message', { data, ports })); },
    windowMessage([packed, origin, source]) { const { data, ports } = unpack(packed); const e = new MessageEvent('message', { origin, source, ports }); of(e).data = data; dispatch(G, e); },
    portMessage([id, packed]) { const p = portObjects.get(id); if (!p) return; const { data, ports } = unpack(packed); const e = new MessageEvent('message', { ports }); of(e).data = data; dispatch(p, e); },
    broadcast([name, packed, origin, sender]) {
      for (const [id, c] of [...channels]) if (id !== sender && c.name === name && channels.has(id)) dispatch(c, new MessageEvent('message', { data: unpack(packed).data, origin }));
    },
    workerReply([id, packed]) {
      const w = workerObjects.get(id);
      if (w && !w._ended) { const { data, ports } = unpack(packed); dispatch(w, new MessageEvent('message', { data, ports })); }
    },
    workerFailed([id, message]) {
      const w = workerObjects.get(id);
      if (w) w._fail(message);
    },
    rejected([promise, reason]) { dispatch(G, new PromiseRejectionEvent('unhandledrejection', { promise, reason, cancelable: true })); },
    mutation: mutated,
    windowProxy,
    windowGone([id, last]) {
      const state = windowStates.get(id);
      if (state) { state.gone = true; state.last = last; windowStates.delete(id); }
    },
    // What an iframe of a data: or blob: address shows; null when there is no such blob.
    frameMarkup(url) {
      const r = localResponse(url.replace(/#.*/s, ''));
      if (!r || !r.body) return null;
      const type = (r.headers[0][1] || 'text/plain').toLowerCase();
      if (/^image\//.test(type)) return `<!DOCTYPE html><body style="margin:0"><img src="${url.replace(/&/g, '&amp;').replace(/"/g, '&quot;')}"></body>`;
      const text = new TextDecoder().decode(r.body);
      if (/html|xml/.test(type)) return text;
      return `<!DOCTYPE html><body><pre style="white-space:pre-wrap;word-wrap:break-word">${text.replace(/&/g, '&amp;').replace(/</g, '&lt;')}</pre></body>`;
    },
    uncaught(e) { windowError(e); },  // a script's uncaught exception (already logged)
    hostMessage(text) {
      const host = G.lwvHost;
      if (!host) return;
      dispatch(host, new MessageEvent('message', { data: text }));  // onmessage too
    },
    ready(state) {
      readyState = state;
      const now = native.now(), names = state === 'interactive' ? ['domInteractive', 'domContentLoadedEventStart', 'domContentLoadedEventEnd'] : state === 'complete' ? ['domComplete', 'loadEventStart', 'loadEventEnd'] : [];
      for (const k of names) { timeline[k] = now; performance.timing[k] = Math.round(performance.timeOrigin + now); }
      dispatch(document, new Event('readystatechange'));
      if (state === 'interactive') {
        dispatch(document, new Event('DOMContentLoaded', { bubbles: true }));
        const first = focusedEl ? null : [...document.querySelectorAll('[autofocus]')].find(focusable);
        if (first) focusTo(first);
      } else if (state === 'complete') {
        const ev = new Event('load');
        of(ev).target = document;
        invoke(G, ev, null);
        // <body onload="..."> belongs to the window
        const body = document.body;
        if (body && body.hasAttribute('onload') && typeof G.onload !== 'function') {
          try { new Function('event', body.getAttribute('onload')).call(G, ev); } catch (e) { reportError(e); }
        }
        dispatch(G, new Event('pageshow'));
      }
    },
  };
})
