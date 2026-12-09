# Embedded players (manual, needs the internet)

Pages that embed a player in an iframe the way sites do: video.js 8 and hls.js 1.5
from jsDelivr, playing Mux's public HLS test stream (Big Buck Bunny).

    (cd tests/embed && python3 -m http.server 18772 --bind 127.0.0.1) &
    build-view/viewer/lwv-view '{"url":"http://127.0.0.1:18772/index.html"}'

With a media host the engine offers no `MediaSource`, so hls.js reports itself
unsupported and the page gives the element the stream URL; video.js does the
same through its own fallback. Both should log a time of about 6 s at 6 s.
