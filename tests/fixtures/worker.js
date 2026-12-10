// for workers.html: a worker from a URL, which uses importScripts and answers with what it sees
importScripts('worker-lib.js');
onmessage = function (e) {
  postMessage({ lib: self.libLoaded, doubled: e.data.map(function (x) { return x * 2; }), noDocument: typeof document,
    noWindow: typeof window, scope: self instanceof WorkerGlobalScope, timers: typeof setTimeout, fetch: typeof fetch,
    location: String(location.href).replace(/^.*\//, '') });
};
