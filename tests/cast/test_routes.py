"""Production IPv4 policy with synthetic routes and no listeners."""
import asyncio
from contextlib import AsyncExitStack, asynccontextmanager
import errno
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, call, patch

import synthetic
from fixture import Gate, MEDIA, host_options, worker


LOCAL, DIRECT = '10.22.16.4', '10.22.16.9'
REMOTE = '10.22.17.9'
OTHER = '203.0.113.8'
TCP, UDP = 50001, 50002


def viewer(ip, tcp=TCP, udp=UDP):
    invite = worker.Invite(ip, tcp, udp, MEDIA, '1'*32, '2'*64, '3'*64)
    with patch.object(worker, 'ViewerPipe'):
        return worker.Viewer(dict(ip=LOCAL, prefix=24, version=2, name='synthetic',
                                  invite=invite.text(), session='4'*32))


class Routes(unittest.IsolatedAsyncioTestCase):
    def test_unicast_peers_in_both_directions(self):
        for ip, prefix in ((REMOTE, 24), (OTHER, 20), ('192.168.76.7', 24),
                           ('100.64.0.1', 32), ('169.254.7.2', 16), ('172.26.100.17', 1),
                           ('10.22.18.255', 23), ('10.22.19.0', 23)):
            for local, bits, peer in ((LOCAL, 24, ip), (ip, prefix, LOCAL)):
                with self.subTest(local=local, peer=peer), patch.object(worker, 'socket') as sockets:
                    interface = worker.Interface(local, bits)
                    probe = sockets.socket.return_value.__enter__.return_value
                    probe.getsockname.return_value = (local, 54321)
                    interface.check_route(peer, TCP)
                    sockets.socket.assert_called_once_with(sockets.AF_INET, sockets.SOCK_DGRAM)
                    probe.connect.assert_called_once_with((peer, TCP))
                    probe.send.assert_not_called()
                    probe.sendto.assert_not_called()

    def test_invalid_peer_never_probed(self):
        interface = worker.Interface(LOCAL, 24)
        with patch.object(worker, 'socket') as sockets:
            for ip in (LOCAL, '10.22.16.0', '10.22.16.255', '127.0.0.1', '0.0.0.0',
                       '0.22.17.9', '127.45.0.1', '224.0.0.1', '239.1.0.1', '240.0.0.1',
                       '255.255.255.255', '10.22.017.9', '::1', 'invalid', None, 1234):
                with self.subTest(ip=ip):
                    self.assertFalse(interface.accepts(ip))
                    with self.assertRaises(ValueError):
                        interface.check_route(ip, UDP)
            sockets.socket.assert_not_called()
        self.assertTrue(worker.Interface('10.22.16.0', 31).accepts('10.22.16.1'))
        for ip, prefix in (('10.22.16.0', 24), ('10.22.16.255', 24), (LOCAL, 0), (LOCAL, 33), (LOCAL, True)):
            with self.assertRaises(ValueError):
                worker.Interface(ip, prefix)

    def test_invite_accepts_only_canonical_unicast(self):
        for ip in (OTHER, '100.64.0.1', '169.254.7.2', '223.255.255.254'):
            invite = worker.Invite(ip, TCP, UDP, MEDIA, '1'*32, '2'*64, '3'*64)
            self.assertEqual(worker.Invite.parse(invite.text()).ip, ip)
        for ip in ('0.1.2.3', '127.0.0.1', '224.0.0.1', '255.255.255.255', '10.02.3.4', '::1'):
            with self.assertRaises(ValueError):
                worker.Invite(ip, TCP, UDP, MEDIA, '1'*32, '2'*64, '3'*64)
            with self.assertRaises(ValueError):
                worker.Interface(ip, 32)

    async def test_tcp_checks_peer_before_tls_without_reverse_probe(self):
        host = SimpleNamespace(interface=worker.Interface(LOCAL, 24), stopping=False, tasks=set(),
                               check_stop=lambda: False, track=Mock(), accept_tls=Mock())
        server, context, inbox = Mock(), Mock(), asyncio.Queue()
        host.listener = context
        invalid, public, routed = Mock(), Mock(), Mock()
        clients = iter(((invalid, '127.0.0.1'), (public, OTHER), (routed, REMOTE)))

        async def accept(_):
            sock, ip = next(clients)
            host.stopping = sock is routed
            return sock, (ip, TCP)

        with patch.object(asyncio.get_running_loop(), 'sock_accept', accept), \
             patch.object(worker, 'socket') as sockets:
            await worker.Host.accept_tcp(host, server, context, inbox)
            sockets.socket.assert_not_called()
        invalid.close.assert_called_once()
        self.assertEqual(host.accept_tls.call_args_list, [call(public, context), call(routed, context)])
        self.assertTrue(inbox.empty())

    async def test_established_endpoints_before_hello_without_reverse_probe(self):
        host = SimpleNamespace(interface=worker.Interface(LOCAL, 24), check_stop=lambda: False)
        for local, peer, valid in ((LOCAL, OTHER, True), (OTHER, DIRECT, False),
                                   (LOCAL, LOCAL, False), (LOCAL, '10.22.16.255', False)):
            link = SimpleNamespace(local=(local, TCP), peer=(peer, 55001), inputs=[Mock()], close=Mock())
            with patch.object(worker, 'socket') as sockets, \
                 patch.object(worker, 'receive', side_effect=EOFError()) as receive:
                await worker.Host.handle(host, link)
                self.assertEqual(receive.await_count, int(valid))
                sockets.socket.assert_not_called()
                link.close.assert_called_once()

    async def test_quic_retry_and_limits_without_reverse_probe(self):
        host = SimpleNamespace(interface=worker.Interface(LOCAL, 24), stopping=False)
        endpoint = worker.Endpoint(host, worker.quic_config(True))
        endpoint._transport = Mock()
        send = endpoint._transport.sendto
        client = worker.QuicConnection(configuration=worker.quic_config(False))
        client.connect((LOCAL, UDP), now=0)
        initial = client.datagrams_to_send(now=0)[0][0]
        peer = (OTHER, 55001)
        with patch.object(worker, 'socket') as sockets:
            endpoint.datagram_received(initial, ('224.0.0.1', UDP))
            host.stopping = True
            endpoint.datagram_received(initial, peer)
            host.stopping = False
            with patch.object(worker, 'MAX_PEERS', 0):
                endpoint.datagram_received(initial, peer)
            send.assert_not_called()
            endpoint.datagram_received(initial, peer)
            send.assert_called_once()
            packet, target = send.call_args.args
            self.assertEqual(target, peer)
            self.assertTrue(worker.pull_quic_header(worker.Buffer(data=packet)).token)
            sockets.socket.assert_not_called()

    async def listener_host(self):
        """Real parent loop, member handshake, gate and QUIC demux. No network."""
        self.gate = Gate()
        self.addCleanup(self.gate.close)
        self.events, self.inbox = asyncio.Queue(), asyncio.Queue()
        host = worker.Host(dict(ip=LOCAL, prefix=24, index=7, **host_options(MEDIA, self.gate)))
        self.host = host
        loop = asyncio.get_running_loop()

        def socket_for(ip):
            sock = Mock()
            sock.getsockname.return_value = ip, TCP + len(self.opened)
            self.opened.append(sock)
            return sock

        def tcp(*_):
            sock = socket_for(None)
            def bind(addr):
                sock.getsockname.return_value = addr[0], sock.getsockname()[1]
            sock.bind.side_effect = bind
            return sock

        async def bind(factory, *, sock):
            endpoint = factory()
            endpoint._transport = sock
            return sock, endpoint

        async def accept(_):
            await asyncio.Future()

        self.opened = []
        self.tcp = self.enterContext(patch.object(worker, 'socket')).socket
        self.tcp.side_effect = tcp
        self.udp = self.enterContext(patch.object(worker, 'udp_socket', side_effect=socket_for))
        self.enterContext(patch.object(loop, 'sock_accept', accept))
        self.bind = self.enterContext(patch.object(loop, 'create_datagram_endpoint', side_effect=bind))
        self.issue = self.enterContext(patch.object(worker, 'issue', side_effect=lambda ip:
            (object(), worker.quic_config(True), f'{len(self.opened):064x}')))
        self.enterContext(patch.object(worker, 'emit', lambda op, **data:
                                       self.events.put_nowait((op, data))))
        self.running = asyncio.create_task(host.run(self.inbox))

        async def close():
            if not self.running.done():
                self.inbox.put_nowait(worker.control('stop'))
            await asyncio.wait_for(self.running, 2)

        self.addAsyncCleanup(close)
        ready = await self.event('ready')
        self.assertEqual(ready, dict(session=host.session, invite=host.invite.text(), trace_v=1))
        self.assertIs(type(ready['trace_v']), int)
        self.assertEqual(host.interface.index, 7)
        return host

    async def event(self, expected):
        async with asyncio.timeout(2):
            while True:
                op, data = await self.events.get()
                if op == expected:
                    return data

    def rebind(self, serial, ip, prefix=24, index=8, session=None):
        self.inbox.put_nowait(worker.control('rebind', serial=serial, ip=ip, prefix=prefix,
                                            index=index, session=session or self.host.session))

    async def test_local_trace_and_route_changes_use_distinct_sequences(self):
        host = await self.listener_host()
        with patch.object(worker, 'time') as clock:
            clock.time_ns.return_value = 90000000000
            clock.monotonic_ns.return_value = 0
            self.inbox.put_nowait(worker.control('trace', session=host.session, serial=1, epoch=1))
            self.assertEqual((await self.event('trace'))['sample'], {})
            for serial, index in ((1, 8), (2, 8)):
                self.rebind(serial, LOCAL, index=index)
                self.assertEqual((await self.event('rebound'))['serial'], serial)
            self.issue.side_effect = LookupError('rejected')
            self.rebind(3, REMOTE)
            self.assertEqual((await self.event('retained'))['serial'], 3)
            clock.monotonic_ns.return_value = 1000000000
            self.inbox.put_nowait(worker.control('trace', session=host.session, serial=2, epoch=1))
            row = (await self.event('trace'))['sample']
            self.assertEqual((row['routes'], row['changes'], row['active']), (1, 0, 0))
            self.assertEqual((host.serial, host.trace_serial), (3, 2))

    async def applicant(self, kind, ip=DIRECT, *, apply=True):
        listener = self.host.listener
        reader = asyncio.StreamReader()
        link = Mock(kind=kind, inputs={0: reader}, peer=(ip, 55001),
                    local=(listener.interface.ip, TCP if kind == 'tcp' else UDP))
        link.pending.return_value = 0
        session = asyncio.Future()

        def feed(op, **fields):
            reader.feed_data(worker.frame(worker.control(op, **fields)))

        async def send(payload):
            item = worker.unpack(payload)
            if item['op'] == 'session':
                session.set_result(item)
                if apply:
                    feed('apply', name='synthetic', room=item['room'], id=item['id'],
                         secret=listener.invite.secret)
            elif item['op'] == 'end':
                feed('bye')

        def submit(raw, lane):
            item = worker.unpack(raw[4:])
            if item['op'] == 'confirm':
                feed('confirmed', nonce=item['nonce'], room=item['room'], id=item['id'])

        link.send, link.submit = send, submit
        feed('hello')
        if kind == 'quic':
            listener.accept(link)
        else:
            self.host.track(self.host.handle(link, listener))
        item = await asyncio.wait_for(session, 2)
        self.assertEqual(item['public'], listener.invite.public)
        if not apply:
            return link, item
        self.assertEqual((await self.event('request'))['id'], item['id'])
        return self.host.members[item['id']]

    async def test_rebind_keeps_live_and_pending_with_original_credentials_and_media_ip(self):
        host = await self.listener_host()
        old = host.listener
        live = await self.applicant('tcp')
        self.inbox.put_nowait(worker.control('allow', id=live.ticket))
        self.assertEqual((await self.event('joined'))['id'], live.ticket)
        pending = await self.applicant('quic', OTHER)
        deadline, plan = pending.deadline, host.plan.copy()
        self.rebind(1, REMOTE)
        answer = await self.event('rebound')
        self.assertEqual(answer, dict(session=host.session, serial=1, invite=host.invite.text()))
        self.assertEqual(worker.Invite.parse(answer['invite']).ip, REMOTE)
        for key in ('room', 'secret', 'pin', 'tcp', 'udp'):
            self.assertNotEqual(getattr(old.invite, key), getattr(host.invite, key))
        self.assertEqual(host.plan, plan)
        self.assertTrue(live.active)
        self.assertEqual(host.budget.pending[pending.ticket], deadline)
        for member in (pending, live):
            self.assertIs(member.interface, old.interface)
            self.assertEqual(member.binding['room'], old.invite.room)
        old.tcp.close.assert_called_once()
        old.udp._transport.close.assert_not_called()
        with patch.object(host, 'video') as video:
            video.SendPath.return_value.setup = {}
            video.SendPath.return_value.probes = AsyncMock()
            live.open_video()
            self.udp.assert_called_with(LOCAL)
            live.close_video()
        self.inbox.put_nowait(worker.control('allow', id=pending.ticket))
        self.assertEqual((await self.event('joined'))['id'], pending.ticket)
        self.assertEqual(pending.binding['room'], old.invite.room)
        self.inbox.put_nowait(worker.control('remove', id=pending.ticket))
        self.assertEqual((await self.event('left'))['id'], pending.ticket)
        async with asyncio.timeout(1):
            while pending.ticket in host.members:
                await asyncio.sleep(0)
        old.udp._transport.close.assert_called_once()
        self.assertTrue(live.active)
        later = await self.applicant('tcp')
        self.assertEqual(later.binding['room'], host.invite.room)
        self.assertNotEqual(later.ticket, pending.ticket)

    async def test_retired_quic_filters_handshakes_and_peer_even_on_known_cid(self):
        host = await self.listener_host()
        endpoint = host.listener.udp
        kept = await self.applicant('quic')
        stale, _ = await self.applicant('quic', apply=False)
        client = worker.QuicConnection(configuration=worker.quic_config(False))
        client.connect((LOCAL, UDP), now=0)
        initial = client.datagrams_to_send(now=0)[0][0]
        cid = worker.pull_quic_header(worker.Buffer(data=initial)).destination_cid
        endpoint._protocols[cid] = stale
        self.rebind(1, REMOTE)
        await self.event('rebound')
        self.assertEqual(endpoint.registered, {kept.link})
        endpoint.datagram_received(initial, stale.peer)
        stale.datagram_received.assert_not_called()
        endpoint._protocols.clear()
        endpoint.datagram_received(initial, kept.link.peer)
        endpoint._protocols[cid] = kept.link
        endpoint.datagram_received(initial, (DIRECT, 55002))
        endpoint.datagram_received(initial, (OTHER, 55001))
        kept.link.datagram_received.assert_not_called()
        unknown_version = initial[:1] + b'\xaa\xbb\xcc\xdd' + initial[5:]
        endpoint.datagram_received(unknown_version, kept.link.peer)
        kept.link.datagram_received.assert_called_once_with(unknown_version, kept.link.peer)
        endpoint._transport.sendto.assert_not_called()
        endpoint.datagram_received(initial, kept.link.peer)
        self.assertEqual(kept.link.datagram_received.call_count, 2)

    async def test_old_apply_delayed_tls_and_retired_tcp_error_cannot_cross_a_b_a(self):
        host = await self.listener_host()
        old = host.listener
        link, session = await self.applicant('tcp', apply=False)
        self.rebind(1, REMOTE)
        await self.event('rebound')
        self.inbox.put_nowait(old)
        self.rebind(2, LOCAL)
        self.assertEqual((await self.event('rebound'))['serial'], 2)
        self.assertNotEqual(host.invite.room, old.invite.room)
        link.inputs[0].feed_data(worker.frame(worker.control('apply', name='stale',
            room=session['room'], id=session['id'], secret=old.invite.secret)))
        await worker.Host.handle(host, link, old)
        sock = Mock()
        with patch.object(asyncio.get_running_loop(), 'connect_accepted_socket') as tls:
            await host.accept_tls(sock, old)
            tls.assert_not_called()
        sock.close.assert_called_once()
        self.assertFalse(host.members or host.budget.pending or old.pending)
        self.assertEqual((await self.applicant('tcp')).interface.ip, LOCAL)

    async def test_same_ip_only_refreshes_prefix_and_index_and_checks_peers(self):
        host = await self.listener_host()
        old = host.listener
        keep = await self.applicant('quic')
        invalid = await self.applicant('tcp', '10.22.16.127')
        self.rebind(1, LOCAL, 25, 11)
        self.assertEqual((await self.event('rebound'))['invite'], old.invite.text())
        self.assertIs(host.listener, old)
        self.issue.assert_called_once_with(LOCAL)
        self.assertEqual(keep.interface.index, 11)
        self.assertEqual(keep.interface.network.prefixlen, 25)
        self.assertFalse(keep.closed.is_set())
        self.assertTrue(invalid.closed.is_set())
        self.assertNotIn(invalid.ticket, host.budget.pending)

    async def test_prefix_change_releases_seat_even_when_member_cleanup_fails(self):
        host = await self.listener_host()
        invalid = await self.applicant('tcp', '10.22.16.127')
        self.inbox.put_nowait(worker.control('allow', id=invalid.ticket))
        self.assertEqual((await self.event('joined'))['id'], invalid.ticket)
        self.assertIn(invalid.ticket, host.budget.active)
        keep = await self.applicant('quic')
        path = invalid.video_path = Mock()
        path.close.side_effect = OSError('media close failed')
        # Same-IP refresh is synchronous. Enable the real video teardown only
        # for this turn, without starting a media socket or encoder.
        with patch.object(host, 'video', True):
            await host.rebind(dict(serial=1, ip=LOCAL, prefix=25, index=8))
        self.assertEqual((await self.event('rebound'))['serial'], 1)
        path.close.assert_called_once()
        self.assertIsNone(invalid.video_path)
        self.assertTrue(invalid.closed.is_set())
        self.assertNotIn(invalid.ticket, host.budget.active)
        self.assertFalse(keep.closed.is_set())
        self.assertIn(keep.ticket, host.budget.pending)

    async def test_failed_candidate_is_not_published_or_allowed_to_drop_old_requests(self):
        host = await self.listener_host()
        old = host.listener
        keep = await self.applicant('tcp')
        self.rebind(1, REMOTE, session=host.session[::-1] + '0')
        self.rebind(0, REMOTE)
        self.rebind(3, REMOTE)
        self.rebind(1, '0.0.0.0')
        self.assertEqual(await self.event('retained'), dict(session=host.session, serial=1))
        self.rebind(1, REMOTE)
        self.issue.assert_called_once_with(LOCAL)
        self.tcp.side_effect = OSError()
        self.rebind(2, REMOTE)
        self.assertEqual(await self.event('retained'), dict(session=host.session, serial=2))
        self.assertIs(host.listener, old)
        self.assertIs(host.invite, old.invite)
        self.assertFalse(keep.closed.is_set())
        old.tcp.close.assert_not_called()
        old.udp._transport.close.assert_not_called()

    async def test_partial_candidate_publishes_only_successfully_bound_transport(self):
        host = await self.listener_host()
        self.bind.side_effect = OSError()
        self.rebind(1, REMOTE)
        invite = worker.Invite.parse((await self.event('rebound'))['invite'])
        self.assertEqual((invite.ip, invite.tcp, invite.udp), (REMOTE, TCP + 2, 0))
        self.opened[-1].close.assert_called_once()
        self.assertEqual((await self.applicant('tcp')).interface.ip, REMOTE)
        self.inbox.put_nowait(host.listener)
        self.assertEqual(await asyncio.wait_for(self.running, 2), 'lost')
        self.assertFalse(host.tasks)

    async def test_rebind_preparation_errors_reply_once_and_keep_previous_admission(self):
        host = await self.listener_host()
        old = host.listener
        issue, bind = self.issue.side_effect, self.bind.side_effect
        self.issue.side_effect = LookupError('issuer failed')
        self.rebind(1, REMOTE)
        self.assertEqual(await asyncio.wait_for(self.events.get(), 2),
                         ('retained', dict(session=host.session, serial=1)))
        self.assertIs(host.listener, old)
        self.assertIsNone(host.rebinding.exception())

        async def fail(factory, *, sock):
            sock.close.side_effect = OSError('candidate UDP close failed')
            self.opened[-2].close.side_effect = OSError('candidate TCP close failed')
            raise TypeError('bind failed')

        self.issue.side_effect, self.bind.side_effect = issue, fail
        self.rebind(2, REMOTE)
        self.assertEqual(await asyncio.wait_for(self.events.get(), 2),
                         ('retained', dict(session=host.session, serial=2)))
        self.assertIsNone(host.rebinding.exception())
        self.assertIs(host.listener, old)
        self.assertIs(host.interface, old.interface)
        self.assertIs(host.invite, old.invite)
        old.tcp.close.assert_not_called()
        old.udp._transport.close.assert_not_called()
        for sock in self.opened[2:]:
            sock.close.assert_called_once()
        self.assertEqual((await self.applicant('tcp')).binding['room'], old.invite.room)
        self.bind.side_effect = bind
        self.rebind(3, REMOTE)
        self.assertEqual((await self.event('rebound'))['serial'], 3)

    async def test_rebind_close_failures_keep_only_registered_links_and_reply_rebound(self):
        host = await self.listener_host()
        old = host.listener
        keep = await self.applicant('quic')
        stale, _ = await self.applicant('tcp', apply=False)
        old.tcp.close.side_effect = OSError('old TCP close failed')
        broken, other = Mock(), Mock()
        broken.close.side_effect = RuntimeError('QUIC handshake close failed')
        old.udp._protocols.update({b'a': broken, b'b': other, b'c': keep.link})
        self.rebind(1, REMOTE)
        answer = await asyncio.wait_for(self.events.get(), 2)
        self.assertEqual(answer, ('rebound', dict(session=host.session, serial=1,
                                                 invite=host.invite.text())))
        self.assertEqual(host.invite.ip, REMOTE)
        self.assertTrue(old.stopping and old.udp.retired)
        self.assertIsNone(host.rebinding.exception())
        async with asyncio.timeout(1):
            while old.pending or not old.acceptor.done():
                await asyncio.sleep(0)
        stale.close.assert_called_once()
        old.tcp.close.assert_called_once()
        broken.close.assert_called_once()
        other.close.assert_called_once()
        keep.link.close.assert_not_called()
        old.udp._transport.close.assert_not_called()
        rejected = Mock()
        old.accept(rejected)
        rejected.close.assert_called_once()
        self.assertEqual(old.udp.registered, {keep.link})
        self.assertEqual(set(host.members), {keep.ticket})
        self.assertTrue(self.events.empty())
        self.inbox.put_nowait(worker.control('deny', id=keep.ticket))
        self.assertEqual((await self.event('left'))['id'], keep.ticket)
        async with asyncio.timeout(1):
            while old.udp.registered:
                await asyncio.sleep(0)
        old.udp._transport.close.assert_called_once()
        self.assertEqual((await self.applicant('tcp')).interface.ip, REMOTE)

    async def test_rebind_parent_write_failure_is_terminal_after_commit(self):
        host = await self.listener_host()
        with patch.object(worker, 'emit', side_effect=BrokenPipeError()) as emit:
            self.rebind(1, REMOTE)
            self.assertEqual(await asyncio.wait_for(self.running, 2), 'lost')
        self.assertEqual(host.invite.ip, REMOTE)
        emit.assert_called_once_with('rebound', session=host.session, serial=1,
                                     invite=host.invite.text())
        for sock in self.opened:
            sock.close.assert_called_once()

    async def test_close_errors_do_not_skip_stop_or_cancel_cleanup(self):
        host = await self.listener_host()
        old = host.listener
        keep = await self.applicant('quic')
        stale, _ = await self.applicant('tcp', apply=False)
        started = asyncio.Event()

        async def blocked(factory, *, sock):
            for resource in self.opened:
                resource.close.side_effect = OSError('close failed')
            started.set()
            await asyncio.Future()

        self.bind.side_effect = blocked
        self.rebind(1, REMOTE)
        await asyncio.wait_for(started.wait(), 2)
        self.inbox.put_nowait(worker.control('stop'))
        self.assertEqual(await asyncio.wait_for(self.running, 2), 'stopped')
        self.assertTrue(host.rebinding.cancelled())
        self.assertTrue(old.acceptor.done() and old.udp.retired)
        self.assertFalse(host.members or host.tasks or old.pending or old.udp.registered)
        self.assertTrue(keep.closed.is_set())
        stale.close.assert_called_once()
        for sock in self.opened:
            sock.close.assert_called_once()
        old.udp._transport.abort.assert_called_once()

    async def test_gate_revoked_while_candidate_finishes_is_terminal_and_never_published(self):
        host = await self.listener_host()
        bind = self.bind.side_effect

        async def revoke(factory, *, sock):
            result = await bind(factory, sock=sock)
            self.gate.byte[0] = 2
            return result

        self.bind.side_effect = revoke
        self.rebind(1, REMOTE)
        self.assertEqual(await asyncio.wait_for(self.running, 2), 'stopped')
        self.assertEqual(host.invite.ip, LOCAL)
        self.assertEqual(len(self.opened), 4)
        for sock in self.opened:
            sock.close.assert_called_once()
        self.assertTrue(self.events.empty())

    async def test_stop_during_candidate_preparation_closes_both_and_emits_no_invitation(self):
        host = await self.listener_host()
        started = asyncio.Event()

        async def blocked(factory, *, sock):
            started.set()
            await asyncio.Future()

        self.bind.side_effect = blocked
        self.rebind(1, REMOTE)
        await asyncio.wait_for(started.wait(), 2)
        self.rebind(2, OTHER)
        self.inbox.put_nowait(worker.control('stop'))
        self.assertEqual(await asyncio.wait_for(self.running, 2), 'stopped')
        self.assertEqual(host.serial, 1)
        self.assertEqual(self.issue.call_count, 2)
        self.assertEqual(len(self.opened), 4)
        for sock in self.opened:
            sock.close.assert_called_once()
        self.assertFalse(host.tasks)
        self.assertTrue(host.rebinding.done())
        self.assertTrue(self.events.empty())

    async def test_fallback_rechecks_selected_source(self):
        client = viewer(REMOTE)
        client.neighbor.set_result(dict(changed=False, resolved=False))
        with patch.object(worker, 'socket') as sockets, \
             patch.object(asyncio.get_running_loop(), 'sock_connect', side_effect=TimeoutError()), \
             patch.object(worker, 'udp_socket') as udp:
            probe = sockets.socket.return_value.__enter__.return_value
            probe.getsockname.side_effect = [(LOCAL, 1234), (OTHER, 1234)]
            async with AsyncExitStack() as stack:
                with self.assertRaises(ValueError):
                    await client.connect(stack)
            self.assertEqual(probe.connect.call_args_list, [call((REMOTE, TCP)), call((REMOTE, UDP))])
            udp.assert_not_called()

    async def test_chart_reply_requires_same_source_or_isolated_loopback(self):
        invite = worker.Invite(OTHER, TCP, UDP, MEDIA, '1'*32, '2'*64, '3'*64).text()
        for peer, source in ((OTHER, LOCAL), (OTHER, DIRECT), (synthetic.LOOP, synthetic.LOOP)):
            loop = peer == synthetic.LOOP
            local = dict(ip=peer if loop else LOCAL, prefix=8 if loop else 24)
            process = AsyncMock()
            process.read.side_effect = [worker.control('neighbor'), EOFError()]
            with patch.object(synthetic.fixture, 'join'), patch.object(worker, 'socket') as sockets:
                probe = sockets.socket.return_value.__enter__.return_value
                probe.getsockname.return_value = (source, 1234)
                with self.assertRaises(EOFError if source == local['ip'] else ValueError):
                    await synthetic.join(process, local, peer, 'loop' if loop else invite)
                if loop:
                    sockets.socket.assert_not_called()
                else:
                    probe.connect.assert_called_once_with((peer, UDP))
                if source == local['ip']:
                    process.send.assert_awaited_once_with('neighbor', resolved=False, changed=False)
                else:
                    process.send.assert_not_called()

    async def test_fallback_limits(self):
        async def trial(ip, expected, *, tcp=TCP, udp=UDP, resolved=False, changed=False,
                        seen=False, error=None, failure=None):
            client = viewer(ip, tcp, udp)
            status = {}
            if changed is not None:
                status['changed'] = changed
            if resolved is not None:
                status['resolved'] = resolved
            client.neighbor.set_result(status)
            attempts = []

            @asynccontextmanager
            async def dial(interface, invite, kind, reply):
                attempts.append(kind)
                if len(attempts) == 1:
                    if seen:
                        reply.set()
                    if error:
                        raise error
                    await asyncio.sleep(1)
                yield kind

            with self.subTest(ip=ip, expected=expected), patch.object(worker, 'dial', dial), \
                 patch.object(worker, 'ATTEMPT', .04):
                async with AsyncExitStack() as stack:
                    if failure:
                        with self.assertRaises(failure):
                            await client.connect(stack)
                    else:
                        self.assertEqual(await client.connect(stack), expected[-1])
                self.assertEqual(attempts, expected)

        await trial(REMOTE, ['tcp', 'quic'])
        await trial(OTHER, ['tcp', 'quic'])
        await trial(DIRECT, ['tcp', 'quic'], resolved=True)
        await trial(DIRECT, ['tcp', 'quic'])
        await trial(OTHER, ['tcp', 'quic'], resolved=None)
        await trial(REMOTE, ['tcp'], changed=None, resolved=True, failure=ValueError)
        await trial(REMOTE, ['tcp'], changed=0, failure=ValueError)
        await trial(REMOTE, ['tcp', 'tcp'], udp=0)
        await trial(REMOTE, ['quic', 'quic'], tcp=0)
        await trial(REMOTE, ['tcp'], changed=True, failure=ValueError)
        await trial(REMOTE, ['tcp'], seen=True, failure=TimeoutError)
        await trial(REMOTE, ['tcp', 'tcp'], error=OSError(errno.EHOSTUNREACH, 'unreachable'))
        for error in (ConnectionRefusedError(), worker.ssl.SSLError(), worker.IdentityError()):
            await trial(REMOTE, ['tcp'], error=error, failure=type(error))


if __name__ == '__main__':
    unittest.main(verbosity=2)
