"""Memory-only Windows packaging checks. No package, executable or sockets."""
from contextlib import nullcontext
import hashlib
from pathlib import Path
import sys
import unittest
from unittest.mock import AsyncMock, Mock, mock_open, patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from package_windows_cast import copy_worker
import windows_cast_package_tests as smoke


LF = "# 合成\nvalue = 2\n".encode()
SHA = hashlib.sha256(LF).hexdigest()


def file_with(data):
    return Mock(read_bytes=Mock(return_value=data), open=mock_open())


class Worker(unittest.TestCase):
    def test_exact_bytes(self):
        for expected in (LF, LF.rstrip(b"\n")):
            for source in (expected, expected.replace(b"\n", b"\r\n"),
                           expected.replace(b"\n", b"\r\n", 1)):
                with self.subTest(source=source):
                    target = file_with(expected)
                    copy_worker(file_with(source), target)
                    target.open.assert_called_once_with("xb")
                    target.open().write.assert_called_once_with(expected)
                    target.read_bytes.assert_called_once_with()

    def test_reject_before_write(self):
        for data in (b"", b"a\rb", b"a\r\r\n", b"a\r\nb\r", b"a\x00b"):
            with self.subTest(data=data):
                target = file_with(data)
                with self.assertRaises(ValueError):
                    copy_worker(file_with(data), target)
                target.open.assert_not_called()

    def test_corrupt_readback(self):
        with self.assertRaises(ValueError):
            copy_worker(file_with(LF), file_with(LF[:-1]))

    def test_raw_hash(self):
        with patch.object(smoke.subprocess, "check_output", return_value=LF) as git:
            self.assertEqual(smoke.head_worker_sha256(), SHA)
            self.assertEqual(git.call_args.args[0][-1], "HEAD:./src/cast/worker.py")
        with patch("builtins.print"):
            smoke.check_worker(file_with(LF), SHA.upper())
        with self.assertRaisesRegex(RuntimeError, "Git blob"):
            smoke.check_worker(file_with(LF.replace(b"= 2", b"= 1")), SHA)
        crlf = LF.replace(b"\n", b"\r\n")
        with self.assertRaisesRegex(RuntimeError, "LF worker"):
            smoke.check_worker(file_with(crlf), hashlib.sha256(crlf).hexdigest())

    def test_offline_controls(self):
        frame = smoke.frame
        fail = frame(dict(op="end", reason="failed"))
        responses = {
            frame(dict(op="prepare", version=2)) + frame(dict(op="stop")):
                frame(dict(op="initialized", version=2)) + frame(dict(op="end", reason="stopped")),
            frame(dict(op="prepare")): fail,
            frame(dict(op="prepare", version=1)): fail,
            frame(dict(op="offline")): fail,
        }

        def fake_run(command, *, input, **kwargs):
            self.assertEqual(command, ["stub", "--cast-worker"])
            return Mock(stdout=responses.pop(input), stderr=b"", returncode=0)

        with patch.object(smoke.subprocess, "run", fake_run):
            smoke.check_offline("stub", "cwd", {})
        self.assertFalse(responses)

    def test_cancel_after_ready(self):
        first = smoke.frame(dict(op="initialized", version=2))
        last = smoke.frame(dict(op="end", reason="stopped"))
        child = Mock(returncode=0, communicate=AsyncMock(return_value=(b"", b"")))
        child.stdin.drain = AsyncMock()
        child.stdout.readexactly = AsyncMock(side_effect=[first[:4], first[4:], last[:4], last[4:]])
        with patch.object(smoke.asyncio, "create_subprocess_exec", AsyncMock(return_value=child)), \
                patch.object(smoke.asyncio, "timeout", return_value=nullcontext()), patch("builtins.print"):
            # Every await completes synchronously in memory. Avoid creating the
            # Windows event loop and its socket pair for these pipe doubles.
            with self.assertRaises(StopIteration):
                smoke.cancel_startup("stub", "cwd", {}).send(None)
        self.assertEqual([entry.args[0] for entry in child.stdin.write.call_args_list],
                         [smoke.frame(dict(op="prepare", version=2)), smoke.frame(dict(op="stop"))])
        child.communicate.assert_awaited_once()
        child.kill.assert_not_called()

    def test_stale_handshake(self):
        for bad in (dict(op="initialized"), dict(op="initialized", version=1),
                    dict(op="initialized", version=2.0)):
            result = Mock(stdout=smoke.frame(bad) + smoke.frame(smoke.STOPPED),
                          stderr=b"", returncode=0)
            with patch.object(smoke.subprocess, "run", return_value=result):
                with self.assertRaisesRegex(RuntimeError, "bad startup event"):
                    smoke.check_offline("stub", "cwd", {})


if __name__ == "__main__":
    unittest.main()
