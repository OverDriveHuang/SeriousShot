"""Offline cases loaded by test_ssm_transport.py. All PCM is synthetic s16le."""

import asyncio
from contextlib import closing
from math import sin, tau
import struct
from types import SimpleNamespace
from unittest.mock import AsyncMock, patch

import fixture
from fixture import worker
import ssm_transport as ssm


PROFILE = dict(video_profile='sunshine-hevc-1', audio_profile='opus-48k-stereo-96-cbr-10-v1')
HEADER = struct.Struct('!cQQQBHH')
BASE = 500000


def opus_record(pts, payload, generation=2, revision=1, *, flags=3, skip=120, valid=360):
    return HEADER.pack(b'O', pts, generation, revision, flags, skip, valid) + payload


def tone(samples, left=431, right=1283):
    return b''.join(struct.pack('<hh', round(14000 * sin(tau * left * i / 48000)),
                                round(9000 * sin(tau * right * i / 48000)))
                    for i in range(samples))


def reference(native, pcm):
    """A fresh, isolated codec pair, without worker buffering or wire framing."""
    padded = pcm + bytes(480)
    padded += bytes(-len(padded) % 1920)
    with closing(ssm.Encoder(native)) as enc, closing(ssm.Decoder(native)) as dec:
        out = b''.join(dec.decode(enc.encode(padded[i:i+1920]))
                       for i in range(0, len(padded), 1920))
    return out[480:480+len(pcm)]


def make_host(case, video=ssm):
    gate = fixture.Gate()
    case.addCleanup(gate.close)
    options = fixture.host_options(fixture.MEDIA, gate)
    host = worker.Host(dict(**options, ip='192.0.2.2', prefix=24), video=video)
    case.addCleanup(host.gate.close)
    if host.opus:
        case.addCleanup(host.opus.clear)
    host.invite = worker.Invite('192.0.2.2', 55001, 55002, fixture.MEDIA,
                                '0' * 32, '1' * 64, '2' * 64)
    return host, gate


class ProfileCases:
    def test_per_viewer_sound_budget_preserves_legacy_pcm(self):
        self.assertEqual((worker.OPUS, worker.OPUS_WIRE), (PROFILE['audio_profile'], 154))
        for enabled, rate in ((False, 1536000), (True, 123200)):
            budget = worker.Budget(8000000, 500000, False, 60, video_udp=enabled)
            cost = 1.3 if enabled else 1.
            limit = 3 * (2000000 * cost + rate + 1)
            for mask in (1, 2, 3):
                budget.sound(1., mask)
                self.assertEqual(budget.audio, rate)
                self.assertEqual(budget.room_at(3, limit), 2000000)
                self.assertEqual(budget.room_at(3, limit - 6), 1999000)
            budget.sound(2., 0)
            self.assertEqual(budget.audio, 0)
            self.assertGreater(budget.room_at(3, limit), 2000000)

    async def test_profile_is_required_on_session_apply_and_approved(self):
        old = dict(video_profile=PROFILE['video_profile'])
        wrong = dict(PROFILE, audio_profile='opus-48k-stereo-96-cbr-20-v1')
        audio_only = dict(audio_profile=PROFILE['audio_profile'])
        for video, expected, mismatches in ((ssm, PROFILE, (old, wrong, audio_only, {})),
                                             (None, {}, (audio_only, old, PROFILE))):
            for profile in (expected, *mismatches):
                with self.subTest(expected=expected, profile=profile):
                    viewer = self.viewer(video=video)
                    viewer.approved = False
                    invite, reader, sent = viewer.invite, asyncio.StreamReader(), []
                    viewer.link = SimpleNamespace(
                        kind='tcp', local=(viewer.interface.ip, 55003), peer=(invite.ip, invite.tcp),
                        inputs={0: reader}, send=AsyncMock(side_effect=sent.append),
                        fingerprint=lambda: invite.pin)
                    reader.feed_data(worker.frame(worker.control(
                        'session', public=invite.public, **viewer.binding, **profile)))
                    if profile != expected:
                        with self.assertRaises(worker.UnsupportedVideo):
                            await viewer.apply()
                        self.assertEqual(sent, [worker.control('hello')])
                    else:
                        await viewer.apply()
                        self.assertEqual(worker.unpack(sent[1]), dict(
                            op='apply', secret=invite.secret, name=viewer.name, **viewer.binding, **expected))
                    approval = dict(op='approved', generation=1, suspended=False,
                                    **viewer.binding, **viewer.mix, **profile)
                    viewer.confirmed = True
                    if profile != expected:
                        with self.assertRaises(worker.UnsupportedVideo):
                            viewer.activate(approval, 0)
                        self.assertFalse(viewer.approved or viewer.approvals)
                    else:
                        viewer.activate(approval, 0)
                        self.assertTrue(viewer.approved)

            host, _ = make_host(self, video)
            for profile in mismatches:
                # A simulated peer answers a valid session with an incompatible
                # apply, even though a conforming peer would stop at session.
                reader, replies = asyncio.StreamReader(), []
                reader.feed_data(worker.frame(worker.control('hello')))

                async def reply(packet):
                    item = worker.unpack(packet)
                    replies.append(item)
                    if item['op'] == 'session':
                        response = worker.control('apply', id=item['id'], room=item['room'],
                                                  name='Test', secret=host.invite.secret, **profile)
                    else:
                        response = worker.control('bye')
                    reader.feed_data(worker.frame(response))

                link = SimpleNamespace(local=(host.interface.ip, 55001), peer=('192.0.2.3', 55003),
                                       inputs={0: reader}, send=reply, close=lambda: None)
                with patch.object(worker.Member, 'run', new_callable=AsyncMock) as run:
                    await host.handle(link)
                    run.assert_not_awaited()
                self.assertEqual([item['op'] for item in replies], ['session', 'end'])
                self.assertEqual(replies[0], dict(op='session', id=replies[0]['id'],
                                  room=host.invite.room, public=host.invite.public, **expected))
                self.assertEqual(replies[1]['reason'], 'unsupported')
                self.assertFalse(host.members or host.budget.pending)

    async def test_pcm_and_opus_cannot_cross_profiles(self):
        pcm = worker.SSC2.pack(b'A', BASE, 2, 1) + bytes(1920)
        compressed = opus_record(BASE, bytes(120))
        old = self.viewer(video=None)
        self.picture(old, BASE)
        await self.accept(old, pcm)
        self.assertEqual(old.packets[-1], pcm)
        with self.assertRaises(ValueError):
            await self.accept(old, compressed)
        current = self.viewer()
        with self.assertRaises(ValueError):
            await self.accept(current, pcm)
        self.assertFalse(current.acks or current.preroll.pending)
        legacy = self.viewer(version=1)
        self.assertIsNone(legacy.opus)
        raw = worker.MEDIA.pack(b'A', BASE) + bytes(1920)
        legacy.legacy_media(raw, 0)
        self.assertEqual(legacy.packets, [raw])
        with self.assertRaises(ValueError):
            legacy.legacy_media(compressed, 0)


class OpusCases:
    def source(self, count=1):
        # Exercise the real gate and admissions. Synthetic viewers already
        # completed the UDP handshake, so this suite never opens a socket.
        self.enterContext(patch.object(worker.Member, 'open_video'))
        self.events = self.enterContext(patch.object(worker, 'emit'))
        self.host, self.gate = make_host(self)
        self.host.proposal = dict(revision=1, pts=BASE, enabled=True)
        self.gate.byte[0] = 1
        self.assertFalse(self.host.check_stop())
        return [self.joined() for _ in range(count)]

    def joined(self, start=BASE, committed=True):
        host, sent = self.host, []
        link = SimpleNamespace(inputs={0: None}, pending=lambda: 0, sent=sent,
                               submit=lambda raw, lane: sent.append((raw, lane)))
        peer = worker.Member(host, link)
        self.addCleanup(peer.close_video)
        host.members[peer.ticket] = peer
        host.budget.active.add(peer.ticket)
        host.budget.stream[peer.ticket] = peer.generation = 2
        peer.active = True
        peer.admission = worker.Admission(peer.ticket, 1, 2, 1, -1, start, start, committed)
        peer.start = peer.video_pts = start
        peer.video_path = SimpleNamespace(endpoint=('192.0.2.3', 55003), close=lambda: None)
        peer.video_deadline = worker.NOW() + worker.FIRST_PICTURE
        return peer

    def push(self, pts, pcm, *, floor=None, revision=1, generation=1):
        packet = fixture.encode_packet(worker.MEDIA.pack(b'A', pts) + pcm, generation,
                                       revision, floor=pts if floor is None else floor)
        self.host.source_packet(packet)

    def drain(self, peer):
        ledger = peer.ledgers[worker.AUDIO]
        count = len(peer.queue)
        self.assertEqual(peer.size, 154 * count)
        for _ in range(count):
            self.assertTrue(peer.write_media())
        self.assertEqual(peer.size, 0)
        self.assertEqual(len(peer.link.sent), count)
        records = []
        for raw, lane in peer.link.sent:
            self.assertEqual((lane, len(raw), raw[:5]), (worker.AUDIO, 154, b'\0\0\0\x96O'))
            self.assertEqual(HEADER.unpack_from(raw, 4)[2], peer.generation)
            records.append(raw[4:])
        peer.link.sent.clear()
        if count:
            self.assertEqual(ledger.sent - ledger.acked, 154 * count)
            peer.accept_ack(dict(op='ack', **peer.binding, lane=worker.AUDIO,
                                 bytes=ledger.sent, generation=peer.generation), worker.NOW())
            self.assertEqual(peer.flight(), 0)
        return records

    async def play(self, records, *, revision=1, start=BASE):
        listener = self.viewer()
        listener.mix['revision'] = revision
        self.picture(listener, start)
        for record in records:
            await self.accept(listener, record)
        self.assertEqual(listener.acks, [(worker.AUDIO, 2, 154)] * len(records))
        self.assertIsNone(listener.opus.decoder)
        return b''.join(packet[25:] for packet in listener.packets[1:])

    async def test_exact_tail_and_first_pcm_over_arbitrary_source_boundaries(self):
        peer, = self.source()
        for index, count in enumerate((1, 359, 360, 361, 479, 480, 481, 839, 840, 841, 959, 960)):
            with self.subTest(samples=count):
                first = BASE + 50000 * index + 1  # deliberately off the mixer grid
                pcm = tone(count)
                now = worker.NOW()
                self.push(first, pcm)
                self.host.maintain(now + .020)
                self.assertEqual(len(peer.queue), count // 480)
                self.host.maintain(worker.NOW() + .031)
                self.assertIsNone(self.host.opus.encoder)
                records = self.drain(peer)
                self.assertEqual(len(records), (count + 120 + 479) // 480)
                cursor = 0
                for i, record in enumerate(records):
                    skip = 120 if i == 0 else 0
                    valid = min(count - cursor, 480 - skip)
                    flags = int(i == 0) | (2 if i + 1 == len(records) else 0)
                    self.assertEqual(HEADER.unpack_from(record), (
                        b'O', first + cursor * 1000000 // 48000, 2, 1, flags, skip, valid))
                    cursor += valid
                self.assertEqual(cursor, count)
                self.assertEqual(await self.play(records), reference(self.native, pcm))

    async def test_one_encoding_three_queues_exact_wire_receipts_and_stereo(self):
        peers = self.source(3)
        pcm = tone(48000)
        with patch.object(ssm.Encoder, 'encode', autospec=True, side_effect=ssm.Encoder.encode) as encode:
            for i in range(100):
                self.push(BASE + i * 10000, pcm[i*1920:(i+1)*1920])
            self.assertEqual(encode.call_count, 100)
            self.assertEqual(len({id(call.args[0]) for call in encode.call_args_list}), 1)
            for a, b, c in zip(*(p.queue for p in peers), strict=True):
                self.assertIs(a.packet, b.packet)
                self.assertIs(a.packet, c.packet)
                self.assertEqual(a.packet[:1], b'A')
                self.assertIsInstance(a.packet, bytes)
            for peer in peers:
                self.assertEqual((len(peer.queue), peer.total()), (100, 15400))
            batches = [self.drain(peer) for peer in peers]
            self.assertEqual(batches[0], batches[1])
            self.assertEqual(batches[1], batches[2])
            self.assertEqual(self.host.budget.audio, 123200)
            self.assertEqual(sum(self.host.bins.values()), 3 * 15400)
            self.assertEqual([p.audio_wire for p in peers], [15400] * 3)
            self.host.opus.finish()
            self.assertEqual(encode.call_count, 101)  # Last 120 samples, not another 10 ms of sound.
            for peer, batch in zip(peers, batches, strict=True):
                batch.extend(self.drain(peer))
        decoded = await self.play(batches[0])
        self.assertEqual(decoded, reference(self.native, pcm))
        self.assertEqual(len(decoded), len(pcm))
        self.assertEqual([await self.play(batch) for batch in batches[1:]], [decoded] * 2)
        for channel in (0, 1):
            # Pointwise normalized RMS bounds check alignment, channel order
            # and amplitude as well as frequency. No post-hoc time shifting.
            src = struct.unpack('<96000h', pcm)[channel::2]
            out = struct.unpack('<96000h', decoded)[channel::2]
            self.assertGreater(max(map(abs, out[:16])), 1000)
            error = sum((a - b) ** 2 for a, b in zip(src, out, strict=True))
            self.assertLess(error, .05 ** 2 * sum(a * a for a in src))

    async def test_thirty_seconds_of_irregular_pcm_do_not_accumulate_pts_error(self):
        peer, = self.source()
        viewer = self.viewer()
        self.picture(viewer, BASE)
        start = 48000 * 86400 + 17
        total = 48000 * 30 + 479
        consumed = received = seq = 0
        sizes = (1, 479, 480, 481, 960, 13, 837, 500)

        def stamp(i):
            return (start + i) * 1000000 // 48000

        while consumed < total:
            size = min(sizes[seq % len(sizes)], total - consumed)
            self.push(stamp(consumed), bytes(size * 4))
            consumed += size
            if consumed == total:
                self.host.opus.finish()
            for record in self.drain(peer):
                await self.accept(viewer, record)
                data = viewer.packets.pop()
                self.assertEqual(worker.atomic(data), (b'A', stamp(received), 2, 1))
                received += (len(data) - 25) // 4
            seq += 1
            if seq % 64 == 0:
                await asyncio.sleep(0)
        self.assertEqual(received, total)
        self.assertEqual(len(viewer.acks), (total + 120 + 479) // 480)
        self.assertIsNone(viewer.opus.decoder)

    async def test_late_and_rejoining_seats_never_inherit_earlier_mix(self):
        fresh = tone(960)
        first_packets = []
        for old in (tone(959, 220, 370), tone(959, 931, 742)):
            survivor, = self.source()
            newcomer = self.joined(committed=False)
            self.push(BASE, old)
            self.assertFalse(newcomer.queue)
            # Two packets are needed to flush the 479 buffered samples plus
            # codec delay. Neither may reach the newly committed viewer.
            start = BASE + 959 * 1000000 // 48000
            newcomer.start = newcomer.admission.start = start
            newcomer.admission.committed = True
            self.push(start, fresh)
            self.host.opus.finish()
            previous, current = self.drain(survivor), self.drain(newcomer)
            self.assertEqual(len(previous), 6)
            self.assertEqual(previous[3:], current)
            self.assertEqual(await self.play(previous[:3]), reference(self.native, old))
            self.assertEqual(await self.play(current, start=start), reference(self.native, fresh))
            self.assertEqual(HEADER.unpack_from(current[0])[4:], (1, 120, 360))
            first_packets.append(current[0])

            # A removed viewer has an unsent record and a pending codec tail.
            self.push(start + 20000, old)
            self.assertTrue(newcomer.queue)
            newcomer.stop('removed')
            self.assertFalse(newcomer.queue or newcomer.write_media() or newcomer.link.sent)
            again_at = start + 20000 + 959 * 1000000 // 48000
            again = self.joined(again_at)
            self.assertNotEqual(newcomer.ticket, again.ticket)
            self.push(again_at, fresh)
            self.host.opus.finish()
            records = self.drain(again)
            self.assertEqual(records[0][25:], current[0][25:])
            self.assertEqual(await self.play(records, start=again_at), reference(self.native, fresh))
            self.assertEqual(self.host.plan['generation'], 1)
            self.assertEqual((survivor.generation, survivor.video_failures), (2, 0))
        self.assertEqual(first_packets[0], first_packets[1])

    async def test_evidence_regression_omits_ineligible_pcm_then_restarts_both_histories(self):
        a, = self.source()
        b = self.joined(510000)
        first, barred, recovered = tone(480), tone(480, 570, 1621), tone(480, 551, 911)
        self.push(510000, first)
        self.push(520000, barred, floor=509999)
        self.assertEqual((len(a.queue), len(b.queue)), (2, 1))
        self.assertEqual(a.queue[-1].evidence, 509999)
        self.push(530000, recovered)
        self.host.opus.finish()
        old, partial = self.drain(a), self.drain(b)
        self.assertEqual([HEADER.unpack_from(p)[1] for p in partial], [510000, 530000, 537500])
        self.assertEqual(old[-2:], partial[-2:])
        self.assertEqual(await self.play(old), reference(self.native, first + barred)
                         + reference(self.native, recovered))
        self.assertEqual(await self.play(partial, start=510000), reference(self.native, first)[:1440]
                         + reference(self.native, recovered))

    async def test_gaps_drain_but_duplicates_and_overlaps_do_not_enter_codec(self):
        peer, = self.source()
        first, last = tone(959), tone(481, 670, 590)
        self.push(BASE, first)
        self.push(BASE, bytes(1920))
        self.push(BASE + 5000, bytes(3840))
        self.push(BASE + 30000, last)
        self.host.opus.finish()
        records = self.drain(peer)
        self.assertEqual([HEADER.unpack_from(p)[1] for p in records],
                         [500000, 507500, 517500, 530000, 537500])
        self.assertEqual(await self.play(records), reference(self.native, first)
                         + reference(self.native, last))

    async def test_mixing_cuts_and_full_stop_clear_pending_and_in_flight_audio(self):
        peer, = self.source()
        listener = self.viewer()
        self.picture(listener, BASE)
        self.push(BASE, tone(959))
        await self.accept(listener, self.drain(peer)[0])
        self.assertIsNotNone(listener.opus.decoder)
        self.push(519979, tone(480))
        self.assertTrue(peer.queue)

        def change(revision, enabled, pts):
            self.gate.byte[0] = 0
            self.host.audio_state(dict(op='audio_state', session=self.host.session, revision=revision,
                                       through=revision-1, enabled=enabled, pts=pts))
            self.gate.byte[0] = int(enabled)
            self.assertFalse(self.host.check_stop())
            self.assertFalse(peer.queue)
            self.assertIsNone(self.host.opus.encoder)
            self.assertTrue(peer.write_control())
            raw, lane = peer.link.sent.pop()
            self.assertEqual((lane, worker.unpack(raw[4:])['op']), (0, 'audio'))
            self.state(listener, 'audio', 2, revision=revision, enabled=enabled, pts=pts)
            self.assertIsNone(listener.opus.decoder)

        change(2, True, 530000)  # Both enabled, but a different mix revision.
        self.push(530000, bytes(1920), revision=1)
        self.push(530000, tone(479), revision=2)
        change(3, False, 540000)
        self.push(540000, tone(960), revision=3)
        self.assertIsNone(self.host.opus.encoder)
        self.assertFalse(peer.queue)
        change(4, True, 560000)
        self.push(560000, bytes(1920), revision=4)
        self.host.opus.finish()
        for record in self.drain(peer):
            await self.accept(listener, record)
        self.assertEqual(self.timestamps(listener), [
            (b'I', BASE), (b'A', BASE), (b'A', 560000), (b'A', 567500)])
        self.assertEqual(b''.join(data[25:] for data in listener.packets[-2:]), bytes(1920))
        self.push(570000, tone(959), revision=4)
        self.gate.byte[0] = 2
        self.assertFalse(peer.write_media())
        self.assertTrue(self.host.stopping)
        self.assertIsNone(self.host.opus.encoder)
        self.assertFalse(peer.queue or peer.link.sent)
        self.assertEqual(peer.size, 0)

    async def test_revoked_gate_and_replaced_seat_are_checked_again_before_handoff(self):
        from dataclasses import replace
        for cut in ('encode', 'handoff', 'seat', 'source'):
            with self.subTest(cut=cut):
                peer, = self.source()
                original = ssm.Encoder.encode

                def encode(codec, pcm):
                    packet = original(codec, pcm)
                    if cut == 'encode':
                        self.gate.byte[0] = 0
                    return packet

                with patch.object(ssm.Encoder, 'encode', encode):
                    self.push(BASE, tone(959))
                if cut == 'encode':
                    self.assertFalse(peer.queue)
                else:
                    self.assertEqual(peer.size, 154)
                    if cut == 'seat':
                        peer.admission = replace(peer.admission)  # Equal fields, different approval.
                        self.assertFalse(peer.write_media())
                    elif cut == 'source':
                        self.host.reconcile(refresh=True)
                        self.assertEqual(self.host.plan['generation'], 2)
                    else:
                        self.gate.byte[0] = 0
                        peer.write_media()
                if cut != 'source':
                    self.gate.byte[0] = 0
                    self.host.check_stop()
                    self.events.assert_any_call('sealed', session=self.host.session, through=1)
                self.host.maintain(worker.NOW() + .031)
                self.assertFalse(peer.link.sent or peer.queue)
                self.assertIsNone(self.host.opus.encoder)

    async def test_compressed_watermark_and_stale_receipt_do_not_credit_new_audio(self):
        peer, = self.source()
        self.push(BASE, tone(480))
        peer.link.pending = lambda: worker.FLIGHT - 153
        self.assertFalse(peer.write_media())
        self.assertEqual(peer.size, 154)
        peer.link.pending = lambda: worker.FLIGHT - 154
        self.assertTrue(peer.write_media())
        self.assertEqual((peer.size, peer.flight()), (0, 154))
        receipt = dict(op='ack', **peer.binding, lane=worker.AUDIO, generation=2)
        for size in (153, 155, 1949):
            with self.assertRaises(ValueError):
                peer.accept_ack(dict(receipt, bytes=size), worker.NOW())
        self.gate.byte[0] = 0
        self.host.check_stop()
        for _ in range(2):
            peer.accept_ack(dict(receipt, bytes=154), worker.NOW())
        self.assertEqual((peer.flight(), peer.audio_wire, peer.delivered), (0, 0, 0))
        self.assertFalse(self.host.bins)

    async def test_full_queue_resync_keeps_other_viewers_continuous(self):
        fast, slow = self.source(2)
        pcm = tone(960)
        self.push(BASE, pcm[:1920])
        slow.link.pending = lambda: worker.MAX_BACKLOG - worker.RESERVE - 2 * 154 + 1
        self.push(510000, pcm[1920:])
        self.host.opus.finish()
        self.assertEqual((slow.generation, slow.video_failures), (3, 1))
        self.assertFalse(slow.queue or slow.link.sent or slow.admission.committed)
        self.assertEqual((fast.generation, fast.video_failures, self.host.plan['generation']), (2, 0, 1))
        self.assertEqual(await self.play(self.drain(fast)), reference(self.native, pcm))

    async def test_invalid_packets_do_not_reach_the_player_or_earn_receipts(self):
        with closing(ssm.Encoder(self.native)) as encoder:
            self.assertEqual(encoder.delay, 120)
            payload = encoder.encode(tone(480))
            for bad in (bytes(1919), bytes(1921)):
                with self.assertRaises(ValueError):
                    encoder.encode(bad)
        encoder.close()
        with self.assertRaises(ValueError):
            encoder.encode(bytes(1920))
        valid = opus_record(BASE, payload, flags=1)
        invalid = [valid[:-1], valid + b'!', opus_record(BASE, payload, generation=0),
                   opus_record(BASE, payload, revision=0), opus_record(2**53, payload)]
        for flags, skip, count in ((4, 0, 480), (3, 0, 360), (1, 119, 360), (1, 120, 359),
                                    (3, 120, 361), (3, 120, 0), (2, 1, 1), (0, 0, 480)):
            invalid.append(opus_record(BASE, payload, flags=flags, skip=skip, valid=count))
        # Wrong stereo flag, duration or frame count despite a valid outer size.
        invalid.extend(opus_record(BASE, bytes([toc]) + payload[1:])
                       for toc in (payload[0] & ~4, payload[0] ^ 8, payload[0] | 1))
        for i, raw in enumerate(invalid):
            with self.subTest(packet=i):
                viewer = self.viewer()
                with self.assertRaises(ValueError):
                    await self.accept(viewer, raw)
                self.assertFalse(viewer.acks or viewer.packets or viewer.preroll.pending)
        viewer = self.viewer('quic')
        with self.assertRaises(ValueError):
            await viewer.accept_packet(valid, worker.VIDEO)
        self.assertFalse(viewer.acks)
        await self.accept(viewer, valid)
        for pts in (BASE, 507499, 507501, 517500):
            with self.assertRaises(ValueError):
                await self.accept(viewer, opus_record(pts, payload, flags=0, skip=0, valid=480))
        with self.assertRaises(ValueError):
            await self.accept(viewer, valid)  # duplicate reset
        self.assertEqual(viewer.acks, [(worker.AUDIO, 2, 154)])

    async def test_quic_waits_for_control_tcp_refuses_and_stale_packets_do_not_decode(self):
        with closing(ssm.Encoder(self.native)) as encoder:
            payload = encoder.encode(tone(480))
        future = opus_record(530000, payload, revision=2, flags=1)
        tcp = self.viewer()
        with self.assertRaises(ValueError):
            await self.accept(tcp, future)
        self.assertFalse(tcp.acks)
        viewer = self.viewer('quic')
        pending = asyncio.create_task(self.accept(viewer, future))
        self.addAsyncCleanup(worker.cancel, pending)
        await asyncio.sleep(0)
        self.assertFalse(pending.done() or viewer.acks)
        self.state(viewer, 'audio', 2, revision=2, pts=520000, enabled=True)
        await asyncio.wait_for(pending, 1)
        current = viewer.opus.decoder
        self.assertIsNotNone(current)
        for raw in (opus_record(540000, bytes(120), generation=1, revision=2),
                    opus_record(540000, bytes(120)), opus_record(510000, bytes(120), revision=2)):
            await self.accept(viewer, raw)  # Invalid codec data must not enter the current decoder.
            self.assertIs(viewer.opus.decoder, current)
        self.assertEqual(len(viewer.preroll.pending), 1)
        self.assertEqual(viewer.acks, [(worker.AUDIO, epoch, 154) for epoch in (2, 1, 2, 2)])
        self.state(viewer, 'paused', 3, reason='decoder')
        self.assertIsNone(viewer.opus.decoder)
        self.assertFalse(viewer.preroll.pending)
        await self.accept(viewer, opus_record(550000, bytes(120), generation=3, revision=2))
        self.assertIsNone(viewer.opus.decoder)
        self.state(viewer, 'resumed', 4, revision=2, pts=520000, enabled=True)
        await self.accept(viewer, opus_record(560000, payload, generation=4, revision=2, flags=1))
        self.assertIsNotNone(viewer.opus.decoder)
        viewer.seal('removed')
        self.assertIsNone(viewer.opus.decoder)
        self.assertFalse(viewer.preroll.pending)
        await self.accept(viewer, opus_record(570000, payload, generation=4, revision=2))
        self.assertEqual(len(viewer.acks), 6)
