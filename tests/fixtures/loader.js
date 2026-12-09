// fetch() a JSON description, then load the playlist with XHR as hls.js does.
fetch('api.json').then(function (r) { return r.json(); }).then(function (j) {
  var x = new XMLHttpRequest();
  x.open('GET', new URL(j.stream, location.href).href);
  x.onload = function () {};
  x.send();
});
