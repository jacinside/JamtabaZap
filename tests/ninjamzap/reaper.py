#!/usr/bin/env python3
# Copyright (c) 2026 Javier Cordero
# SPDX-License-Identifier: GPL-3.0-or-later
"""The VST plugin in a real DAW, on a throwaway Windows machine: REAPER loads it, opens its window and
joins a room of a local server, where its audio and its video have to arrive.

  python reaper.py <REAPER's folder>      # a portable install; with suite.py's JT_VST, JT_SERVER_EXE
"""
import os
import subprocess
import sys
import time

import suite
from suite import USER, Server, Sniffer, check

STARTUP = """
local log = io.open([[%s]], "a")
local function note(...) log:write(table.concat({...}, " "), "\\n"); log:flush() end
note("reaper", reaper.GetAppVersion())
reaper.InsertTrackAtIndex(0, true)
local track = reaper.GetTrack(0, 0)
local fx = reaper.TrackFX_AddByName(track, "JamtabaZap", false, -1)
note("plugin", tostring(fx))
reaper.TrackFX_Show(track, fx, 3)
note("window opened")
local last = 0
local function watch()
  if reaper.time_precise() - last > 5 then
    last = reaper.time_precise()
    local ok, mode = reaper.GetAudioDeviceInfo("MODE", "")
    note("audio running", tostring(reaper.Audio_IsRunning()), tostring(ok), tostring(mode))
  end
  reaper.defer(watch)
end
watch()
"""

PROBE = """
local log = io.open([[%s]], "a")
local start = reaper.time_precise()
local function watch()
  if reaper.time_precise() - start > 3 then
    local _, mode = reaper.GetAudioDeviceInfo("MODE", "")
    log:write("running ", tostring(reaper.Audio_IsRunning()), " ", mode, "\\n")
    log:close()
    return
  end
  reaper.defer(watch)
end
watch()
"""

SCREENSHOT = """
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
$b = [System.Windows.Forms.SystemInformation]::VirtualScreen
$i = New-Object System.Drawing.Bitmap $b.Width, $b.Height
[System.Drawing.Graphics]::FromImage($i).CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
$i.Save('%s')
"""


def screenshot(path):
    subprocess.run(["powershell", "-NoProfile", "-Command", SCREENSHOT % path], timeout=60)


def command(folder):
    return [os.path.join(folder, "reaper.exe"), "-cfgfile", os.path.join(folder, "reaper.ini"), "-nosplash", "-newinst"]


def configure(folder, mode):
    with open(os.path.join(folder, "reaper.ini"), "w") as f:
        f.write(f"[REAPER]\nvstpath64={os.path.dirname(os.path.abspath(suite.VST))}\n"
                f"[audioconfig]\nmode={mode}\ndummy_srate=48000\ndummy_blocksize=512\n")


def find_audio(folder, out):
    """There's no sound card: the number of the audio system that runs without one, REAPER's dummy."""
    for mode in range(10):
        notes = os.path.join(out, f"audio-{mode}.txt")
        open(notes, "w").close()
        configure(folder, mode)
        with open(os.path.join(folder, "Scripts", "__startup.lua"), "w") as f:
            f.write(PROBE % notes)
        proc = subprocess.Popen(command(folder))
        text, deadline = "", time.time() + 20
        while not text.endswith("\n") and time.time() < deadline:
            time.sleep(0.5)
            with open(notes) as f:
                text = f.read()
        if not text:
            screenshot(os.path.join(out, f"audio-{mode}.png"))
        proc.kill()
        proc.wait(10)
        print(f"    audio system {mode}: {text.strip() or 'no answer'}", flush=True)
        if text.startswith("running 1"):
            return mode
    return None


def main():
    folder = os.path.abspath(sys.argv[1])
    out = os.path.join(suite.OUT, "reaper")
    os.makedirs(out)
    if os.environ.get("JT_WIPE_SETTINGS") != "1":
        sys.exit("this would clear JamtabaZap's settings: set JT_WIPE_SETTINGS=1 if that's fine")
    suite.clear(os.path.join(os.environ["APPDATA"], "JamtabaZap"))

    notes = os.path.join(out, "reaper.txt")
    control = os.path.join(out, "control.txt")
    open(control, "w").close()
    open(notes, "w").close()
    os.makedirs(os.path.join(folder, "Scripts"), exist_ok=True)
    mode = find_audio(folder, out)
    if mode is None:
        sys.exit("no audio system runs in REAPER here")
    configure(folder, mode)
    with open(os.path.join(folder, "Scripts", "__startup.lua"), "w") as f:
        f.write(STARTUP % notes)

    def wait_note(text, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            with open(notes) as f:
                if text in f.read():
                    return True
            time.sleep(0.5)
        return False

    server = Server(out)
    sniff = Sniffer(server.port)
    env = dict(os.environ, JT_TEST_CONTROL=control, JT_TEST_CAMERA="1280x720@30")
    proc = subprocess.Popen(command(folder), env=env,
                            stdout=open(os.path.join(out, "plugin.log"), "w"), stderr=subprocess.STDOUT)
    try:
        check(wait_note("plugin 0", 90), "REAPER starts and loads the plugin")
        check(wait_note("window opened", 60), "its window opens")
        time.sleep(5)
        screenshot(os.path.join(out, "loaded.png"))
        check(proc.poll() is None, "REAPER is still running")
        with open(control, "a", newline="\n") as f:
            f.write(f"connect localhost {server.port} {USER}\ncamera on\n")
        check(sniff.wait_intervals(USER, "OGGv", 2, 60), "its audio arrives in the room")
        check(sniff.wait_intervals(USER, "H264", 2, 40), "and its video")
        check(proc.poll() is None, "and REAPER goes on")
        print("   PASS")
        return 0
    except suite.Failed:
        print(f"   FAIL (REAPER's exit code: {proc.poll()})")
        return 1
    finally:
        try:
            screenshot(os.path.join(out, "end.png"))
        finally:
            with open(notes) as f:
                print(f.read())
            for name in ("reaper.ini",):
                with open(os.path.join(folder, name), errors="replace") as f, open(os.path.join(out, name), "w") as copy:
                    copy.write(f.read())
            log = os.path.join(os.environ["APPDATA"], "JamtabaZap", "VstPlugin", "log.txt")
            if os.path.exists(log):
                with open(log, encoding="utf-8", errors="replace") as f, open(os.path.join(out, "log.txt"), "w", encoding="utf-8") as copy:
                    copy.write(f.read())
            proc.kill()
            sniff.stop()
            server.stop()


if __name__ == "__main__":
    sys.exit(main())
