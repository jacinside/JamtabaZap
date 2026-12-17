#!/usr/bin/env python3
# Copyright (c) 2026 Javier Cordero
# SPDX-License-Identifier: GPL-3.0-or-later
"""The VST plugin in a real DAW, on a throwaway Windows machine: REAPER loads it, opens its window and
joins a room of a local server, where its audio has to arrive, and its video if it has a simulated camera.
Then the window is closed and opened, and the plugin taken out and put back.

  python reaper.py <REAPER's folder> <JamTaba's original plugin> <plugin.dll>...

Each plugin runs twice: on a clean machine, and after JamTaba itself has run in REAPER and left its
settings. JT_SERVER_EXE and JT_WIPE_SETTINGS are suite.py's.
"""
import os
import shutil
import subprocess
import sys
import time

import suite
from suite import USER, Server, Sniffer, check

DUMMY_AUDIO = 4  # in reaper.ini: the audio system that needs no sound card

# Does what's appended to a file, one word per line, and writes down what it did.
STARTUP = """
local log = io.open([[%(notes)s]], "a")
local function note(...)
  log:write(table.concat({...}, " "), "\\n")
  log:flush()
end
reaper.InsertTrackAtIndex(0, true)
local track = reaper.GetTrack(0, 0)
local actions = {
  add = function() note("plugin", reaper.TrackFX_AddByName(track, "%(name)s", false, -1)) end,
  open = function() reaper.TrackFX_Show(track, 0, 3) end,
  close = function() reaper.TrackFX_Show(track, 0, 2) end,
  remove = function() reaper.TrackFX_Delete(track, 0) end,
}
note("audio", reaper.Audio_IsRunning())
local done = 0
local function watch()
  local count = 0
  for line in io.lines([[%(actions)s]]) do
    count = count + 1
    if count > done then
      done = count
      actions[line]()
      note("done", count, line)
    end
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


class Reaper:
    def __init__(self, folder, plugin, name, out, extra_env=None):
        os.makedirs(out)
        self.out, self.count = out, 0
        self.notes, self.actions = os.path.join(out, "reaper.txt"), os.path.join(out, "actions.txt")
        for path in (self.notes, self.actions):
            open(path, "w").close()
        plugins = os.path.join(out, "plugins")  # REAPER sees only this one
        os.makedirs(plugins)
        shutil.copy(plugin, plugins)
        for parent, _, files in os.walk(folder):  # what it remembers of other plugins
            for file in files:
                if file.startswith("reaper-vstplugins"):
                    os.remove(os.path.join(parent, file))
        ini = os.path.join(folder, "reaper.ini")
        with open(ini, "w") as f:
            f.write(f"[REAPER]\nvstpath64={plugins}\n"
                    f"[audioconfig]\nmode={DUMMY_AUDIO}\ndummy_srate=48000\ndummy_blocksize=512\n")
        os.makedirs(os.path.join(folder, "Scripts"), exist_ok=True)
        with open(os.path.join(folder, "Scripts", "__startup.lua"), "w") as f:
            f.write(STARTUP % dict(notes=self.notes, actions=self.actions, name=name))
        self.proc = subprocess.Popen([os.path.join(folder, "reaper.exe"), "-cfgfile", ini, "-nosplash", "-newinst"],
                                     env=dict(os.environ, **(extra_env or {})),
                                     stdout=open(os.path.join(out, "plugin.log"), "w"), stderr=subprocess.STDOUT)
        check(self.wait_note("audio 1", 60), "REAPER starts, with its dummy audio running")

    def wait_note(self, text, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline and self.proc.poll() is None:
            with open(self.notes) as f:
                if text in f.read().splitlines():
                    return True
            time.sleep(0.3)
        return False

    def act(self, action, what, then=4):
        self.count += 1
        with open(self.actions, "a", newline="\n") as f:
            f.write(action + "\n")
        done = self.wait_note(f"done {self.count} {action}", 60)
        time.sleep(then)
        self.screenshot(f"{self.count}-{action}.png")
        check(done and self.proc.poll() is None, what)

    def screenshot(self, name):
        subprocess.run(["powershell", "-NoProfile", "-Command", SCREENSHOT % os.path.join(self.out, name)], timeout=60)

    def stop(self):
        code = self.proc.poll()
        if code is not None:
            print(f"    REAPER had ended by itself, with code {code & 0xFFFFFFFF:#x}")
        self.proc.kill()
        self.proc.wait(10)


def clear_settings():
    for name in ("JamtabaZap", "JamTaba 2"):
        suite.clear(os.path.join(os.environ["APPDATA"], name))


def run(folder, plugin, out):
    control = os.path.join(out, "control.txt")
    os.makedirs(out, exist_ok=True)
    open(control, "w").close()
    server = Server(out)
    sniff = Sniffer(server.port)
    reaper = None

    def command(line):
        with open(control, "a", newline="\n") as f:
            f.write(line + "\n")

    try:
        reaper = Reaper(folder, plugin, "JamtabaZap", os.path.join(out, "reaper"),
                        dict(JT_TEST_CONTROL=control, JT_TEST_CAMERA="1280x720@30"))
        reaper.act("add", "it loads the plugin")
        check(reaper.wait_note("plugin 0", 1), "and it's the one asked for")
        reaper.act("open", "its window opens")
        command(f"connect localhost {server.port} {USER}")
        check(sniff.wait_intervals(USER, "OGGv", 2, 60), "its audio arrives in the room")
        with open(plugin, "rb") as f:
            has_camera = b"testcamera" in f.read()
        if has_camera:  # since beta.7
            command("camera on")
            check(sniff.wait_intervals(USER, "H264", 2, 40), "and its video")
        reaper.act("close", "its window closes")
        heard = len(sniff.of(USER, "OGGv"))
        check(sniff.wait_intervals(USER, "OGGv", heard + 2, 40), "with the window closed the audio goes on")
        reaper.act("open", "it opens again")
        command("leave")
        time.sleep(3)
        reaper.act("remove", "the plugin is taken out")
        reaper.act("add", "and put back")
        reaper.act("open", "and its window opens", then=8)
        return True
    except suite.Failed:
        return False
    finally:
        if reaper:
            reaper.screenshot("end.png")
            reaper.stop()
        for name in ("JamtabaZap", "JamTaba 2"):
            settings = os.path.join(os.environ["APPDATA"], name, "VstPlugin")
            if os.path.isdir(settings):
                shutil.copytree(settings, os.path.join(out, "settings", name), dirs_exist_ok=True)
        sniff.stop()
        server.stop()


def main():
    if os.environ.get("JT_WIPE_SETTINGS") != "1":
        sys.exit("this would clear JamTaba's and JamtabaZap's settings: set JT_WIPE_SETTINGS=1 if that's fine")
    folder, original, plugins = os.path.abspath(sys.argv[1]), sys.argv[2], sys.argv[3:]
    out = os.path.join(suite.OUT, "reaper")
    results = []
    for number, plugin in enumerate(plugins, 1):
        for after_jamtaba in (False, True):
            title = f"{plugin}, " + ("after JamTaba" if after_jamtaba else "clean")
            where = os.path.join(out, f"{number}-{'after-jamtaba' if after_jamtaba else 'clean'}")
            print(f"== {title}", flush=True)
            clear_settings()
            ready = True
            if after_jamtaba:
                reaper = None
                try:
                    reaper = Reaper(folder, original, "Jamtaba", os.path.join(where, "jamtaba"))
                    reaper.act("add", "JamTaba itself loads")
                    reaper.act("open", "its window opens", then=8)
                    reaper.act("remove", "it's taken out, and leaves its settings")
                    left = os.path.join(os.environ["APPDATA"], "JamTaba 2", "VstPlugin")
                    check(os.path.isdir(left) and any(f.endswith(".json") for f in os.listdir(left)), "they are there")
                except suite.Failed:
                    ready = False
                finally:
                    if reaper:
                        reaper.stop()
            passed = ready and run(folder, plugin, where)
            print(f"   {'PASS' if passed else 'FAIL'}\n", flush=True)
            results.append((title, passed))
    print("== summary of REAPER")
    for title, passed in results:
        print(f"{'PASS' if passed else 'FAIL'}  {title}")
    return 0 if all(passed for _, passed in results) else 1


if __name__ == "__main__":
    sys.exit(main())
