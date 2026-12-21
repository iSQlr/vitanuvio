#!/usr/bin/env python3
import os
import sys
import threading
import unittest
from types import SimpleNamespace
from urllib.error import HTTPError
from urllib.request import urlopen
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from tools.vitanuvio_transcode_server import TranscodeServer, ffmpeg_command, split_stream_target


class TranscodeServerTests(unittest.TestCase):
    def test_decodes_supported_headers(self):
        source, headers = split_stream_target(
            "https://media.example/live.m3u8?token=a%2Fb"
            "|User-Agent=Vita%2FNuvio&Referer=https%3A%2F%2Fportal.example%2F"
        )
        self.assertEqual(source, "https://media.example/live.m3u8?token=a%2Fb")
        self.assertEqual(headers, {
            "User-Agent": "Vita/Nuvio",
            "Referer": "https://portal.example/",
        })

    def test_rejects_unsupported_headers_and_schemes(self):
        with self.assertRaises(ValueError):
            split_stream_target("https://media.example/live|Authorization=secret")
        with self.assertRaises(ValueError):
            split_stream_target("file:///etc/passwd")

    def test_ffmpeg_output_is_h264_aac_mpegts(self):
        config = SimpleNamespace(
            ffmpeg="/usr/bin/ffmpeg",
            max_width=1280,
            max_height=720,
            preset="veryfast",
            video_bitrate="2500k",
            video_buffer="5000k",
            audio_bitrate="128k",
        )
        command = ffmpeg_command(config, "https://media.example/live", {"User-Agent": "Vita"})
        self.assertEqual(command[0], "/usr/bin/ffmpeg")
        self.assertIn("User-Agent: Vita\r\n", command)
        self.assertIn("libx264", command)
        self.assertEqual(command[-2:], ["mpegts", "pipe:1"])

    def test_ping_endpoint_returns_exact_ok_body(self):
        server = TranscodeServer(("127.0.0.1", 0), SimpleNamespace(max_streams=1))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with urlopen(f"http://127.0.0.1:{server.server_port}/ping", timeout=3) as response:
                self.assertEqual(response.status, 200)
                self.assertEqual(response.read(), b"ok")
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=3)

    def test_invalid_play_request_is_rejected(self):
        server = TranscodeServer(("127.0.0.1", 0), SimpleNamespace(max_streams=1))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with self.assertRaises(HTTPError) as error:
                urlopen(f"http://127.0.0.1:{server.server_port}/play?url=file%3A%2F%2F%2Ftmp%2Fx", timeout=3)
            self.assertEqual(error.exception.code, 400)
            error.exception.close()
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=3)

    def test_play_streams_ffmpeg_output_to_the_client(self):
        server = TranscodeServer(("127.0.0.1", 0), SimpleNamespace(max_streams=1))
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        command = [
            sys.executable,
            "-c",
            "import sys; sys.stdout.buffer.write(b'mpegts-test')",
        ]
        try:
            with mock.patch("tools.vitanuvio_transcode_server.ffmpeg_command", return_value=command) as ffmpeg:
                with urlopen(
                    f"http://127.0.0.1:{server.server_port}/play/resume?url=https%3A%2F%2Fmedia.example%2Fmovie&start_ms=14250",
                    timeout=3,
                ) as response:
                    self.assertEqual(response.status, 200)
                    self.assertEqual(response.headers.get_content_type(), "video/mp2t")
                    self.assertEqual(response.read(), b"mpegts-test")
                ffmpeg.assert_called_once_with(server.config, "https://media.example/movie", {}, 14250)
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=3)


if __name__ == "__main__":
    unittest.main()
