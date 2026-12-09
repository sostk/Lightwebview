// A tiny stand-in for a player library: setup({file}) gives the file to a <video>.
window.player = {
  setup(o) {
    const v = document.createElement('video');
    document.body.appendChild(v);
    if (v.canPlayType('application/vnd.apple.mpegurl')) { v.src = o.file; v.play(); }
  },
};
