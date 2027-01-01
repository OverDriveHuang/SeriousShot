"""Offline observer checks. No network, playback, devices or real identities."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import stat
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from fixture import worker as w
import recovery_trace as trace
from test_budget import admitted, sample, train
from test_receipts import replay


class RecoveryTrace(unittest.TestCase):
    def test_passive_and_local(self):
        def tools():
            return [sys.monitoring.get_tool(i) for i in range(6)]

        initial = tools()
        for ref, floor in ((4000000, 1000000), (16000000, 2500000)):
            for mode in ('baseline', 'delay', 'pressure', 'slow'):
                expected = replay(ref, floor, mode)
                with trace.observe(w) as report:
                    self.assertEqual(replay(ref, floor, mode), expected)
                self.assertEqual(tools(), initial)
                self.assertEqual((report['errors'], report['dropped']), (0, 0))
                rows = report['rows']
                probes = [p for p in rows if p['event'] == 'probe']
                self.assertEqual(probes[0]['first'], [1])
                self.assertEqual(probes[1]['resumed'], [1])
                self.assertEqual(probes[1]['paused'], [2])
                self.assertGreater(probes[2]['peers'][0]['single_bps'], 0)
                self.assertGreater(probes[2]['shared_bps'], 0)
                self.assertEqual(probes[2]['receipt'], 'accepted')
                if mode == 'baseline':
                    self.assertEqual(probes[-1]['resumed'], [2])
                    self.assertTrue(probes[-1]['paired'])
                    self.assertEqual(probes[-1]['prior'], probes[-2]['round'])
                    self.assertTrue(any(row.get('blocked') for row in rows))
                if mode == 'slow':
                    self.assertFalse(probes[-1]['peers'][0]['playable'])
                    self.assertEqual([p['target_bps'] for p in rows
                                      if p['event'] == 'promote' and p['ok']],
                                     expected['increases'])

    def test_no_media_receipt(self):
        with trace.observe(w) as report:
            b = admitted(2)
            for n in range(1, 5):
                sample(b, n/4, 24000000, decode=(1,))
            attempt, replies = train(b, 2, 100000000)
            self.assertFalse(b.finish_probe(2.01, attempt, replies))
            attempt, replies = train(b, 4, 100000000)
            for i in range(500):
                b.receipts.add(4.01-(499-i)*.002, 400, i != 187)
            self.assertFalse(b.finish_probe(4.01, attempt, replies))
        self.assertEqual(report['errors'], 0)
        row, unhealthy = report['rows']
        self.assertEqual(row['receipt'], 'incomplete')
        self.assertEqual(unhealthy['receipt'], 'unhealthy')
        self.assertEqual(row['decision'], 'receipt_window')
        self.assertIsNone(row['media_bps'])
        self.assertTrue(row['peers'][0]['valid'])

    def test_excluded_and_throttled(self):
        keys = ['z-secret-ticket', 'a-secret-ticket']
        with trace.observe(w) as report:
            b = w.Budget(4000000, 1000000, False, 30)
            members = {}
            for key in keys:
                b.request(0, key)
                seq = b.allow(0, key)
                self.assertTrue(b.confirm(0, key, seq) and b.joined(0, key, seq))
                members[key] = SimpleNamespace(
                    active=True, suspended=True, controls=[b'secret-control'],
                    flight=lambda: 93, link=SimpleNamespace(pending=lambda: 57),
                    pulse=SimpleNamespace(rtt=lambda now: 0))
            for now in (.25, .5):
                sample(b, now, 1200000, b.active)
            host = SimpleNamespace(members=members, budget=b, changed=SimpleNamespace(set=lambda: None))
            for now in (2, 2.1, 2.999, 3):
                w.Host.probes(host, now)
            member = members[keys[1]]
            member.controls.clear()
            member.flight = member.link.pending = lambda: 0
            member.pulse.rtt = lambda now: .004
            w.Host.probes(host, 3.1)
            self.assertFalse(b.finish_probe(4.6, b.train, {}))
        self.assertNotIn('secret', json.dumps(report))
        self.assertEqual(report['errors'], 0)
        wait, second, probe = report['rows']
        self.assertEqual([wait['ms'], second['ms']], [2000, 3000])
        self.assertEqual(wait['paused'], [1, 2])
        self.assertEqual(probe['available'], [2])
        self.assertEqual(probe['decision'], 'no_valid_reply')
        self.assertEqual(probe['excluded'], [dict(seat=1, available=False, present=True,
                          active=True, suspended=True, controls=True, flight=93, pending=57, rtt=False)])

    def test_isolated_entry(self):
        async def fake():
            replay(4000000, 1000000, 'baseline')
            print('worker')

        with (tempfile.TemporaryDirectory() as directory,
              patch.dict(sys.modules, {'network_worker': w}), patch.object(w, 'main', fake),
              patch.object(trace, 'MAX_ROWS', 2), contextlib.redirect_stdout(io.StringIO()) as out):
            path = Path(directory).resolve() / 'report.json'
            with patch.object(sys, 'argv', ['trace', str(path)]):
                if os.name == 'posix' and hasattr(os, 'fchmod'):
                    trace.main()
                    saved = path.read_bytes()
                    with self.assertRaises(FileExistsError):
                        trace.main()
                    self.assertEqual(saved, path.read_bytes())
                    self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
                else:
                    with self.assertRaises(NotImplementedError):
                        trace.main()
                    self.assertFalse(path.exists())
                    stream = io.StringIO()
                    trace.write_report(w, stream)
                    saved = stream.getvalue()
            self.assertEqual(len(json.loads(saved)['rows']), 2)
            self.assertGreater(json.loads(saved)['dropped'], 0)
            self.assertEqual(out.getvalue(), 'worker\n')
            with (patch.object(sys, 'argv', ['trace', 'secret.json']),
                  self.assertRaisesRegex(SystemExit, '^Recovery chart failed$')):
                runpy.run_path(trace.__file__, run_name='__main__')


if __name__ == '__main__':
    unittest.main(verbosity=2)
