#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Plays videos through the test bench like the browser add-on does, and reads the bench's log.

webOS 4 keeps the video plane closed until the app has described the picture, and every
pipeline has a window of its own there. Nobody notices without a TV if one of the two is
missing, so this checks that every pipeline gets both.

    sh tools/webmedia-test/build.sh && python3 tools/webmedia-test/player_test.py
"""
import json
import os
import re
import socket
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HELLO, CAPS, DATA, FLUSH, EOS, STATE, RECT, VOLUME, SEGMENT = range(1, 10)
KEYFRAME = 1
BENCH = sys.argv[1] if len(sys.argv) > 1 else "build/webmedia-test/webmedia-test"


def message(kind, body):
    body = json.dumps(body).encode() if isinstance(body, dict) else body
    return struct.pack("<II", kind, len(body)) + body


def video(epoch, first, seconds):
    """Frames of 40 ms from the given time in seconds on, with a keyframe every second"""
    out = message(SEGMENT, struct.pack("<qdI", int(first * 1e9), 1.0, epoch))
    for i in range(int(seconds * 25)):
        pts = int(first * 1e9) + i * 40_000_000
        flags = 0 if i % 25 else KEYFRAME
        out += message(DATA, struct.pack("<qqqII", pts, pts, 40_000_000, flags, epoch) + bytes(500))
    return out


class Bench:
    """The media server with its emulated decoder, and a page's video stream to it"""

    def __init__(self, name, seconds):
        address = "tvf-player-%d-%s" % (os.getpid(), name)
        env = dict(os.environ, TVF_WEBMEDIA_NAME="@" + address)
        self.process = subprocess.Popen([BENCH, str(seconds)], env=env, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True)
        self.sink = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.sink.connect("\0" + address)
                break
            except OSError:
                time.sleep(0.05)
        self.send(message(HELLO, {"session": name, "stream": "video"}),
                  message(CAPS, {"codec": "H264", "width": 1280, "height": 720, "fps": 25}),
                  message(RECT, {"x": 0, "y": 0, "w": 1280, "h": 720}))

    def send(self, *messages):
        self.sink.sendall(b"".join(messages))

    def log(self):
        """Wait for the end of the bench"""
        log = self.process.communicate()[0]
        self.sink.close()
        return log


def play(on=True):
    return message(STATE, {"playing": on})


def plane():
    """The page changes the size of the video and seeks"""
    b = Bench("plane", 4)
    b.send(play(), video(0, 0, 3))
    time.sleep(0.8)
    b.send(message(RECT, {"x": 640, "y": 60, "w": 576, "h": 324}))
    time.sleep(0.4)
    b.send(message(FLUSH, struct.pack("<I", 1)), video(1, 30, 3))
    time.sleep(0.8)
    b.send(message(RECT, {"x": 0, "y": 0, "w": 1280, "h": 720}))
    log = b.log()
    pipes = re.findall(r"\[smp\] create (\S+)", log)
    yield "two pipelines, one before and one after the seek", len(pipes) == 2, log
    for n, (pipe, window) in enumerate(zip(pipes, ("960,90 864x486", "0,0 0x0")), 1):
        yield "pipeline %d: the TV knows the picture" % n, "[smp] %s told about the picture: 1920x1080\n" % pipe in log, log
        yield "pipeline %d: its window follows the page" % n, "[smp] %s window %s\n" % (pipe, window) in log, log


def check(scenario):
    return [(what, ok and "Sanitizer" not in log and "runtime error" not in log, log) for what, ok, log in scenario()]


scenarios = [plane]
failed = 0
with ThreadPoolExecutor(len(scenarios)) as pool:
    for results in pool.map(check, scenarios):
        for what, ok, log in results:
            failed += not ok
            print("%s  %s" % ("ok  " if ok else "FAIL", what))
        if not all(ok for _, ok, _ in results) and "-v" in sys.argv:
            print(results[0][2])
print("%d failed" % failed)
sys.exit(failed != 0)
