"""Explicit old invitations only. The test peer never leaves loopback."""
import asyncio
from contextlib import AsyncExitStack
import secrets
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

import fixture
from fixture import LOOP, Process, worker


class Legacy(unittest.IsolatedAsyncioTestCase):
    async def test_routed_invite_pins_version_and_peer_before_hello(self):
        local, remote = '10.45.2.6', '203.0.113.8'
        for version, alpn in ((1, worker.LEGACY_ALPN), (2, worker.ALPN)):
            invite = worker.Invite(remote, 51231, 51232, fixture.MEDIA, '1'*32,
                                   '2'*64, '3'*64, version)
            opts = dict(ip=local, prefix=24, version=version, name='synthetic',
                        invite=invite.text(), session='4'*32)
            with patch.object(worker, 'ViewerPipe'):
                with self.assertRaises(ValueError):
                    worker.Viewer(dict(opts, version=3-version))
                viewer = worker.Viewer(opts)
            self.assertEqual(viewer.invite.alpn, alpn)
            for kind, port in (('tcp', invite.tcp), ('quic', invite.udp)):
                send, reader = AsyncMock(), asyncio.StreamReader()
                link = dict(kind=kind, local=(local, 54321), peer=(remote, port),
                            fingerprint=lambda: invite.pin, inputs=[reader], send=send)
                for mismatch in (dict(local=(remote, 54321)), dict(peer=(local, port)),
                                 dict(peer=(remote, port+1)), dict(fingerprint=lambda: '0'*64)):
                    viewer.link = SimpleNamespace(**(link | mismatch))
                    with self.assertRaises(worker.IdentityError):
                        await viewer.apply()
                    send.assert_not_called()
                reader.feed_data(worker.frame(worker.control('session', public=invite.public,
                                                             room=invite.room, id='5'*32)))
                viewer.link = SimpleNamespace(**link)
                await viewer.apply()
                self.assertEqual([worker.unpack(c.args[0])['op'] for c in send.await_args_list],
                                 ['hello', 'apply'])
                self.assertFalse(viewer.approved)

    async def old_server(self, protocol):
        async with AsyncExitStack() as stack:
            stack.enter_context(patch.object(worker, 'unicast', fixture.loopback))
            tls, cfg, pin = worker.issue(LOOP)
            tls.set_alpn_protocols([worker.LEGACY_ALPN])
            cfg.alpn_protocols = [worker.LEGACY_ALPN]
            link_ready = asyncio.get_running_loop().create_future()

            def accepted(reader, writer):
                link_ready.set_result(worker.Tcp(reader, writer, worker.LEGACY_ALPN))

            class Server:
                def accept(self, link):
                    link_ready.set_result(link)

            if protocol == 'tcp':
                peer = await stack.enter_async_context(await asyncio.start_server(
                    accepted, LOOP, 0, ssl=tls, ssl_handshake_timeout=3))
                tcp, udp = peer.sockets[0].getsockname()[1], 0
            else:
                def create(*args, **kwargs):
                    return worker.Quic(*args, host=Server(), alpn=worker.LEGACY_ALPN, **kwargs)
                transport, peer = await asyncio.get_running_loop().create_datagram_endpoint(
                    lambda: worker.QuicServer(configuration=cfg, retry=True, create_protocol=create),
                    sock=worker.udp_socket(LOOP))
                stack.callback(peer.close)
                tcp, udp = 0, transport.get_extra_info('sockname')[1]

            media = dict(fixture.MEDIA, color='p3', chroma=444)
            invite = worker.Invite(LOOP, tcp, udp, media, secrets.token_hex(16), pin,
                                   secrets.token_hex(32), version=1)
            viewer = await stack.enter_async_context(Process(loopback=True))
            await fixture.join(viewer, dict(ip=LOOP, prefix=8), 'synthetic', invite.text())
            link = await asyncio.wait_for(link_ready, 4)
            stack.callback(link.close)
            reader = link.inputs[0]
            self.assertEqual(worker.unpack(await worker.receive(reader)), dict(op='hello'))
            binding = dict(room=invite.room, id=secrets.token_hex(16))
            await link.send(worker.control('session', public=invite.public, **binding))
            request = worker.unpack(await worker.receive(reader))
            self.assertTrue(request == dict(op='apply', secret=invite.secret,
                                             name='synthetic', **binding))
            self.assertEqual((await viewer.event('waiting'))['protocol'], protocol)
            nonce = secrets.token_hex(16)
            await link.send(worker.control('confirm', **binding, nonce=nonce))
            self.assertTrue(worker.unpack(await worker.receive(reader)) ==
                            dict(op='confirmed', nonce=nonce, **binding))
            for lane in ((worker.VIDEO, worker.AUDIO, 0) if udp else (0,)):
                await link.send(worker.control('approved', audio=True, **binding), lane)
            self.assertEqual(await viewer.event('approved'), dict(op='approved', media=media,
                                                                  protocol=protocol))
            image = worker.MEDIA.pack(b'I', 123) + b'\x00\x00\x00\x01\x26\x01\x80'
            sound = worker.MEDIA.pack(b'A', 123) + bytes(480*4)
            await link.send(image, worker.VIDEO)
            await link.send(sound, worker.AUDIO)
            self.assertCountEqual([await viewer.read(), await viewer.read()], [image, sound])
            await link.send(worker.control('audio', enabled=False))
            self.assertEqual(await viewer.event('audio'), dict(op='audio', enabled=False))
            await link.send(worker.control('end', reason='stopped', **binding))
            self.assertEqual((await viewer.event('end'))['reason'], 'stopped')

    async def test_explicit_ssc1_tcp(self):
        await self.old_server('tcp')

    async def test_explicit_ssc1_quic(self):
        await self.old_server('quic')

    async def test_reject_legacy_host_and_inconsistent_version(self):
        for mode in ('old-host', 'wrong-version', 'invalid-new-media'):
            async with Process(loopback=True) as proc:
                await fixture.prepare(proc)
                gate = fixture.Gate()
                self.addCleanup(gate.close)
                opts = fixture.host_options(fixture.MEDIA, gate)
                if mode == 'old-host':
                    opts['version'] = 1
                elif mode == 'wrong-version':
                    # There is no server. Failure must precede any network attempt.
                    with patch.object(worker, 'unicast', fixture.loopback):
                        invite = worker.Invite(LOOP, 12345, 0, fixture.MEDIA, '1'*32, '2'*64, '3'*64)
                        with patch.object(worker, 'Interface') as interface:
                            with self.assertRaises(ValueError):
                                worker.Viewer(dict(ip=LOOP, prefix=8, version=1, name='synthetic',
                                                   invite=invite.text(), session='4'*32))
                            interface.return_value.check_route.assert_not_called()
                    await proc.send('stop')
                    await proc.event('end')
                    continue
                else:
                    opts['media'] = dict(fixture.MEDIA, color='p3', chroma=444)
                await proc.send('host', ip=LOOP, prefix=8, **opts)
                self.assertEqual((await proc.event('end'))['reason'], 'failed')


if __name__ == '__main__':
    unittest.main(verbosity=2)
