"""Exercise split live HLS and adaptive quality on localhost."""
import os
from pathlib import Path
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

root = Path(__file__).resolve().parents[1]
audio_started = threading.Event()
seen = []


class Origin(BaseHTTPRequestHandler):
    def do_GET(self):
        name = self.path[1:]
        seen.append(name)
        if name.startswith("audio") and name.endswith(".ts"):
            audio_started.set()
        if name.startswith("high") and name.endswith(".ts"):
            audio_started.wait(2)
            seen.append("video-release")
        path = work / name
        if path.parent != work or not path.is_file():
            self.send_error(404)
            return
        data = path.read_bytes()
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if name.startswith("high") and name.endswith(".ts"):
            # Pace the first response below its advertised 7.7 Mbit/s.
            import time
            time.sleep(0.65)
        self.wfile.write(data)


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    core = "common media es ts hls reader aes128 dash xml fmp4".split()
    subprocess.run(["cc", "-Isrc/core", '-DDATA_DIR="."', "tests/media_probe.c",
                    *(f"src/core/{unit}.c" for unit in core),
                    "src/platform/net_desktop.c", "-lcurl", "-lpthread",
                    "-o", work / "probe"], cwd=root, check=True)
    for name, size in [("high", "640x360"), ("low", "320x180"), ("audio", "")]:
        args = (["-i", f"testsrc2=size={size}:rate=25", "-c:v", "libx264",
                 "-preset", "ultrafast", "-g", "50"] if size else
                ["-i", "sine", "-c:a", "aac"])
        subprocess.run(["ffmpeg", "-loglevel", "error", "-f", "lavfi", *args,
                        "-t", "8", "-hls_time", "2", "-hls_flags", "omit_endlist",
                        name + ".m3u8"], cwd=work, check=True)
    (work / "master.m3u8").write_text("""#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="English",DEFAULT=YES,URI="audio.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=7729000,RESOLUTION=640x360,CODECS="avc1.42e01e,mp4a.40.2",AUDIO="a"
high.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=600000,RESOLUTION=320x180,CODECS="avc1.42e01e,mp4a.40.2",AUDIO="a"
low.m3u8
""")
    with ThreadingHTTPServer(("127.0.0.1", 0), Origin) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            url = f"http://127.0.0.1:{server.server_port}/master.m3u8"
            output = subprocess.check_output(["./probe", url, "5"], cwd=work,
                    env=dict(os.environ, VN_MAXQ="-720"), timeout=15, text=True)
        finally:
            server.shutdown()
    print(output, seen)
    assert seen.index("audio0.ts") < seen.index("video-release")
    assert "low.m3u8" in seen and "low1.ts" in seen
    assert "video 200 packets" in output and "bad 0" in output
    assert "audio 0 frames" not in output
