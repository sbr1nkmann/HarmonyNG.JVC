#!/usr/bin/env python3
"""The rules every Harmony-NG plugin has to keep: check_rules() of harmony-ng-plugins.

Usage: test_hub_rules.py <checkout of Harmony-NG/harmony-ng-plugins>"""
import os
import queue
import subprocess
import sys
import tempfile

from test_jvc_projector import CC, FAST, ROOT, FakeProjector

sys.path.insert(0, os.path.join(sys.argv[1], "scripts"))
from fake_hub import check_rules, failures  # noqa: E402

work = tempfile.mkdtemp(prefix="jvc-rules-", dir="/tmp")
binary = os.path.join(work, "jvc_projector")
subprocess.run([CC, "-Wall", "-Werror", "-Os", "-I", os.path.join(ROOT, "common"), *FAST,
                os.path.join(ROOT, "jvc_projector.c"), "-o", binary], check=True)
got = queue.Queue()


class Recorder(FakeProjector):
    def on_frame(self, frame, sock):
        super().on_frame(frame, sock)
        if frame[0] == 0x21:
            got.put(frame)


def seen(timeout):
    try:
        return got.get(timeout=timeout)
    except queue.Empty:
        return None


proj = Recorder(state="1")
check_rules(binary, work, os.path.join(ROOT, "manifest.json"), {"host": "127.0.0.1", "port": proj.port},
            "Menu", seen=seen, once="Menu")
proj.close()
sys.exit(1 if (failures() if callable(failures) else failures) else 0)
