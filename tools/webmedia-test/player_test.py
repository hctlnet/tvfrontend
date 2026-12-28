#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Plays videos through the test bench like the browser add-on does, and reads the bench's log.

It checks what nobody notices without a TV:

* webOS 4 keeps the video plane closed until the app has described the picture, and every
  pipeline has a window of its own there.
* A pipeline that never starts to play is replaced by a new one, but only if nothing else
  explains why it does not play.
* The TV takes the decoder of the oldest pipeline when it needs one for another. A video that the
  page has paused then has to let go of it at once, and gets a new one when it plays again.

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
KEYFRAME, ENCRYPTED = 1, 4
WIDEVINE = "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed"
BENCH = sys.argv[1] if len(sys.argv) > 1 else "build/webmedia-test/webmedia-test"


def message(kind, body):
    body = json.dumps(body).encode() if isinstance(body, dict) else body
    return struct.pack("<II", kind, len(body)) + body


def video(epoch, first, seconds, encrypted=False):
    """Frames of 40 ms from the given time in seconds on, with a keyframe every second"""
    out = message(SEGMENT, struct.pack("<qdI", int(first * 1e9), 1.0, epoch))
    unit, crypto = bytes(500), b""
    if encrypted:  # one subsample that covers the unit, for a session that does not exist
        crypto = struct.pack("<BBBBIII", 1, 8, 16, 1, 0, 0, 1) + bytes(24) + b"x" + struct.pack("<II", 0, 500)
        crypto = struct.pack("<I", len(crypto)) + crypto
    for i in range(int(seconds * 25)):
        pts = int(first * 1e9) + i * 40_000_000
        flags = (0 if i % 25 else KEYFRAME) | (ENCRYPTED if encrypted else 0)
        out += message(DATA, struct.pack("<qqqII", pts, pts, 40_000_000, flags, epoch) + crypto + unit)
    return out


class Stream:
    """A page's video stream to the media server"""

    def __init__(self, address, name, encrypted=False):
        self.address = address
        self.sink = socket.socket(socket.AF_UNIX)
        for _ in range(100):
            try:
                self.sink.connect("\0" + address)
                break
            except OSError:
                time.sleep(0.05)
        caps = {"codec": "H264", "width": 1280, "height": 720, "fps": 25}
        if encrypted:
            caps["protection"] = WIDEVINE
        self.send(message(HELLO, {"session": name, "stream": "video"}), message(CAPS, caps),
                  message(RECT, {"x": 0, "y": 0, "w": 1280, "h": 720}))

    def send(self, *messages):
        self.sink.sendall(b"".join(messages))

    def close(self):
        self.sink.close()


class Bench(Stream):
    """The media server with its emulated decoder, and one stream to it"""

    def __init__(self, name, seconds, stuck=0, encrypted=False, decode=0, decoders=2):
        address = "tvf-player-%d-%s" % (os.getpid(), name)
        env = dict(os.environ, TVF_WEBMEDIA_NAME="@" + address, STUCK=str(stuck),
                   DECODE_MS=str(decode), DECODERS=str(decoders))
        self.process = subprocess.Popen([BENCH, str(seconds)], env=env, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True)
        super().__init__(address, name, encrypted)

    def log(self):
        """Wait for the end of the bench"""
        log = self.process.communicate()[0]
        self.close()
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


def loads(log):
    return re.findall(r"Load #\d+ from (\S+) s, first picture at (\S+) s", log)


def patience(log):
    """How long the pipelines that were replaced had been told to play, in seconds"""
    told = [float(t) for t in re.findall(r"\[\s*([\d.]+)\] \[smp\] play", log)]
    replaced = [float(t) for t in re.findall(r"\[\s*([\d.]+)\] .* does not start to play", log)]
    return [(b - a) / 1000 for a, b in zip(told, replaced)]


def never_starts():
    """The first pipeline stays on its first picture, in the middle of a video"""
    b = Bench("stuck", 6, stuck=1)
    b.send(play(), video(0, 10, 8))
    log = b.log()
    yield "a pipeline that never starts is replaced once", len(loads(log)) == 2, log
    yield "but not before it has had one and a half seconds", all(1.5 <= t < 2.2 for t in patience(log)), log
    yield "the new one begins at the same place", len(set(loads(log))) == 1, log
    yield "and plays", ": PLAYING" in log, log


def short_video():
    """The TV has taken the whole video and does not start"""
    b = Bench("short", 6, stuck=1)
    b.send(play(), video(0, 0, 1), message(EOS, struct.pack("<I", 0)))
    log = b.log()
    ok = len(loads(log)) == 2 and ": PLAYING" in log and all(1.5 <= t < 2.2 for t in patience(log))
    yield "the same with a video that fits into the TV's buffer", ok, log


def gives_up():
    """No pipeline ever starts"""
    b = Bench("hopeless", 9, stuck=99)
    b.send(play(), video(0, 0, 8))
    log = b.log()
    ok = len(loads(log)) == 3 and all(1.5 <= t < 2.2 for t in patience(log))
    yield "after two new pipelines it is left alone", ok, log


def slow_decoder():
    """The TV decodes for four seconds until it gets to the picture of a seek"""
    b = Bench("slow", 7, decode=4000)
    b.send(play(), video(0, 0, 8))
    log = b.log()
    yield "one that is still decoding is left alone", len(loads(log)) == 1 and ": PLAYING" in log, log


def starved():
    """The page has only one second of video"""
    b = Bench("starved", 6, stuck=1)
    b.send(play(), video(0, 0, 1))
    log = b.log()
    yield "a pipeline that waits for the page's data is left alone", len(loads(log)) == 1, log


def paused():
    """The page has not started the video yet, then it does, and pauses it again and again"""
    b = Bench("paused", 12, stuck=1)
    b.send(video(0, 0, 8))
    time.sleep(3)
    for _ in range(3):
        b.send(play())
        time.sleep(1.0)
        b.send(play(False))
        time.sleep(0.5)
    log = b.log()
    yield "a paused one is left alone", len(loads(log)) == 1, log


def no_key():
    """The licence takes long"""
    b = Bench("nokey", 6, stuck=1, encrypted=True)
    b.send(play(), video(0, 0, 8, encrypted=True))
    log = b.log()
    yield "one that waits for the licence is left alone", len(loads(log)) == 1 and " waiting (" in log, log


def far_target():
    """A seek to the end of a long segment: the window is full of video from before the target"""
    b = Bench("far", 5)
    b.audio = socket.socket(socket.AF_UNIX)
    b.audio.connect("\0" + b.address)
    b.audio.sendall(message(HELLO, {"session": "far", "stream": "audio"}) +
                    message(CAPS, {"codec": "AAC", "rate": 48000, "channels": 2}) +
                    message(SEGMENT, struct.pack("<qdI", int(9e9), 1.0, 0)))
    b.send(play(), message(SEGMENT, struct.pack("<qdI", int(9e9), 1.0, 0)))
    # 8 Mbit/s: 4 MiB are four seconds, and the page sends no more until something has been taken
    for i in range(100):
        pts = i * 40_000_000
        b.send(message(DATA, struct.pack("<qqqII", pts, pts, 40_000_000, 0 if i % 25 else KEYFRAME, 0) + bytes(40_000)))
        b.audio.sendall(message(DATA, struct.pack("<qqqII", pts, pts, 40_000_000, KEYFRAME, 0) + bytes(300)))
    log = b.log()
    b.audio.close()
    yield "it is loaded without the sound at the target", loads(log) == [("0.000", "9.000")], log


def decoder_taken():
    """The page pauses a video, plays another one, and then goes on with the first. The TV has one decoder"""
    first = Bench("taken", 9, decoders=1)
    first.send(play(), video(0, 0, 12))
    time.sleep(1.5)
    first.send(play(False))
    time.sleep(0.3)
    second = Stream(first.address, "second")
    second.send(play(), video(0, 100, 6))
    time.sleep(1.5)
    second.close()
    time.sleep(0.5)
    first.send(play())
    log = first.log()
    waits = [float(ms) for ms in re.findall(r"Load\(\) -> ok after (\S+) ms", log)]
    yield "a paused video gives its decoder to another one at once", len(waits) == 3 and max(waits) < 500, log
    starts = [float(t) for _, t in loads(log)]
    yield "and goes on where it was when it plays again", len(starts) == 3 and 0.5 < starts[2] < 2.5 and log.count(": PLAYING") == 3, log
    yield "without an error for the page", "ERROR 18 601" not in log and "decoder unloaded" not in log, log


def check(scenario):
    return [(what, ok and "Sanitizer" not in log and "runtime error" not in log, log) for what, ok, log in scenario()]


scenarios = [plane, never_starts, short_video, gives_up, slow_decoder, starved, paused, no_key, far_target, decoder_taken]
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
