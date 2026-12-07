#!/usr/bin/env python3
"""Host test for field_daemon's render-health parsing (no device, no adb)."""
import importlib.util
import pathlib

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("field_daemon",
                                              HERE / "field_daemon.py")
fd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fd)


class FakeTime:
    def __init__(self):
        self.now = 0.0

    def monotonic(self):
        self.now += 0.05
        return self.now

    def sleep(self, _s):
        pass


def feed(raw):
    fd.shell = lambda cmd, serial=None, timeout=30, _r=raw: _r


def main():
    cases = [
        ("frames=0 health=0", (0, 0)),
        ("frames=17 health=1", (17, 1)),
        ("frames=3", (3, 0)),
        ("health=1", (0, 1)),
        ("", (0, 0)),
        ("garbage", (0, 0)),
    ]
    for raw, want in cases:
        feed(raw)
        got = fd.read_health("S")
        assert got == want, f"read_health({raw!r}) = {got}, want {want}"

    fd.time = FakeTime()

    feed("frames=0 health=0")
    assert fd.wait_for_frames("S", timeout=0.1) is True, "no producer must pass"

    feed("frames=9 health=1")
    assert fd.wait_for_frames("S", timeout=0.1) is True, "frames must pass"

    feed("frames=0 health=1")
    assert fd.wait_for_frames("S", timeout=0.1) is False, "black screen must fail"

    test_capture()
    print("test_field_health: OK (parse + wait_for_frames + capture)")
    return 0


def test_capture():
    import tempfile

    calls = []

    def fake_adb(*args, serial=None, timeout=30):
        calls.append(args)
        if len(args) >= 3 and args[0] == "pull":
            pathlib.Path(args[2]).write_bytes(b"x")
        return 0, ""

    fd.adb = fake_adb
    fd.shell = lambda cmd, serial=None, timeout=30: (
        "width=1920\nheight=1080\n" if "capture.meta" in cmd else "")
    with tempfile.TemporaryDirectory() as d:
        res = fd.capture_screenshot("S", d, timeout=0.1)
        assert res is not None, res
        raw, meta = res
        assert pathlib.Path(raw).exists() and pathlib.Path(meta).exists()
        assert any(a[0] == "pull" for a in calls), calls

    fd.shell = lambda cmd, serial=None, timeout=30: ""
    with tempfile.TemporaryDirectory() as d:
        assert fd.capture_screenshot("S", d, timeout=0.1) is None
    print("test_field_capture: OK (pull + timeout)")


if __name__ == "__main__":
    raise SystemExit(main())
