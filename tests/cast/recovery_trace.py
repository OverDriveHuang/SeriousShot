"""Read-only recovery diagnostics for one isolated CPython 3.12+ chart host.

Times are relative to the first admission. A resumed seat is a budget decision,
not proof of playback. Compare it with the independent viewer receipts.
"""
import asyncio
from contextlib import contextmanager
import json
import os
import sys


MAX_ROWS = 256


def _rate(value):
    return None if value is None else round(value)


def _decision(local, success):
    # Describe the return site using variables actually reached, without
    # replaying any threshold, freshness, pairing or eligibility checks.
    if success:
        return 'resumed'
    if 'valid' not in local:
        return 'invalidated'
    if 'sample' in local and local['sample'] is None:
        return 'receipt_window'
    if not local['valid']:
        return 'no_valid_reply'
    if 'result' not in local:
        return 'shared_capacity'
    if 'common' in local:
        return 'paired_capacity'
    if local['self'].probes:
        return 'first_round'
    return 'no_ready_peer'


@contextmanager
def observe(worker):
    """Observe one host from before admission until shutdown. No global events."""
    monitor = sys.monitoring
    budget = worker.Budget
    joined = budget.joined.__code__
    begin = budget.begin_probe.__code__
    estimate = worker.estimate.__code__
    receipt = worker.Receipts.read.__code__
    finish = budget.finish_probe.__code__
    promote = budget.promote.__code__
    probes = worker.Host.probes.__code__
    watched = (joined, begin, estimate, receipt, finish, promote, probes)
    report = dict(rows=[], dropped=0, errors=0)
    seats = {}
    rates = {}
    eligibility = {}
    windows = {}
    origin = None
    last_wait = float('-inf')
    blocked = None

    def ids(keys):
        return sorted(seats[k] for k in keys)

    def record(now, event, **data):
        if len(report['rows']) >= MAX_ROWS:
            report['dropped'] += 1
            return
        report['rows'].append(dict(ms=round((now-origin)*1000), event=event, **data))

    def exclusions(local, train):
        # Snapshot only read-only counters on this same synchronous host tick.
        # A selected member has already been assigned a new Probe by this point.
        b = local['b']
        waiting = b.active if b.frozen else set(b.paused)
        excluded = []
        for key in sorted(waiting.difference(train.keys if train else ()), key=seats.get):
            member = local['self'].members.get(key)
            item = dict(seat=seats[key], available=key in local['available'],
                        present=member is not None)
            if member:
                item.update(active=bool(member.active), suspended=bool(member.suspended),
                            controls=bool(member.controls), flight=int(member.flight()),
                            pending=int(member.link.pending()),
                            rtt=bool(member.pulse.rtt(local['now'])))
            excluded.append(item)
        return dict(available=ids(local['available']), excluded=excluded)

    def settlement(frame, local, success):
        train = local['train']
        if train is None:
            return
        b = local['self']
        prior = local.get('before', {})
        peers = []
        for key in train.keys:
            ack = local['replies'].get(key)
            rate = rates.get((train.token, key))
            old = prior.get(key)
            peers.append(dict(
                seat=seats[key], ack=ack is not None, valid=key in local.get('valid', {}),
                fresh=bool(ack and ack.fresh), playable=bool(ack and ack.playable),
                rtt_us=round(ack.rtt*1e6) if ack else None,
                last_us=round((ack.last-train.at)*1e6) if ack else None,
                single_bps=_rate(rate*(1-b.reserve)) if rate is not None else None,
                prior_bps=_rate(old[0]) if old else None,
                prior_shared_bps=_rate(old[2]) if old else None,
                prior_age_ms=round((train.at-old[1])*1000) if old else None))
        _, target, _, audio, frozen, _ = train.scope
        record(local['now'], 'probe', line=frame.f_lineno, round=train.token,
               duration_ms=round((local['now']-train.at)*1000), size=train.size,
               prior=train.prior, paired=bool(local.get('paired')), frozen=frozen,
               target_bps=target, audio_bps=audio, want_bps=local.get('want'),
               peers=peers, first=ids(b.probes), resumed=ids(local['ready']) if success else [],
               receipt=windows.get(train.token),
               **eligibility.get(train.token, {}),
               paused=ids(b.active if b.frozen else b.paused), after_bps=b.target,
               decision=_decision(local, success), ok=bool(success),
               **{key+'_bps': _rate(local.get(key)) for key in
                  ('media', 'recurring', 'common_probe', 'total', 'occupied', 'shared', 'common')})

    def returned(code, offset, result):
        nonlocal origin, last_wait, blocked
        try:
            frame = sys._getframe(1)
            local = frame.f_locals
            if code is joined:
                if result:
                    if origin is None:
                        origin = local['now']
                    seats.setdefault(local['key'], len(seats)+1)
            elif code is begin:
                if result is not None:
                    rates.clear()
                    eligibility.clear()
                    windows.clear()
            elif code is estimate:
                if local['ack'] is not None:
                    rates[local['train'].token, local['ack'].key] = result
            elif code is receipt:
                # A gap in bins and a complete but unhealthy interval return
                # the same None. Only the latter reaches the per-slot loop.
                windows[local['train'].token] = (
                    'accepted' if result is not None else
                    'unhealthy' if 'healthy' in local else 'incomplete')
            elif code is finish:
                settlement(frame, local, result)
            elif code is probes:
                if 'available' not in local:
                    return
                train = local['train']
                if train is not None:
                    eligibility[train.token] = exclusions(local, train)
                elif local['now']-last_wait >= 1:
                    b = local['b']
                    last_wait = local['now']
                    record(last_wait, 'unavailable', **exclusions(local, None),
                           paused=ids(b.active if b.frozen else b.paused),
                           first=ids(b.probes), frozen=b.frozen, target_bps=b.target)
            elif code is promote and 'network' in local:
                b = local['self']
                pair = b.recovery
                if result or (pair and pair.blocked and blocked != pair.first.token):
                    blocked = None if result else pair.first.token
                    record(local['now'], 'promote', ok=bool(result), blocked=blocked,
                           network=bool(local['network']), device=bool(local['device']),
                           target_bps=b.target, fps=b.fps, limit_bps=_rate(b.limit),
                           paused=ids(b.paused))
        except Exception:
            # Never propagate an observation failure into the host event loop.
            report['errors'] += 1

    tool = next(i for i in range(5, -1, -1) if monitor.get_tool(i) is None)
    monitor.use_tool_id(tool, 'isolated recovery chart')
    try:
        monitor.register_callback(tool, monitor.events.PY_RETURN, returned)
        for code in watched:
            monitor.set_local_events(tool, code, monitor.events.PY_RETURN)
        yield report
    finally:
        if hasattr(monitor, 'clear_tool_id'):
            monitor.clear_tool_id(tool)
        else:
            # CPython 3.12 does not clear local events or callbacks on free.
            for code in watched:
                monitor.set_local_events(tool, code, 0)
            monitor.register_callback(tool, monitor.events.PY_RETURN, None)
        monitor.free_tool_id(tool)


def write_report(worker, stream):
    with observe(worker) as report:
        asyncio.run(worker.main())
    json.dump(report, stream, allow_nan=False, separators=(',', ':'))
    stream.write('\n')


def main():
    if len(sys.argv) != 2 or not os.path.isabs(sys.argv[1]) or not sys.argv[1].endswith('.json'):
        raise ValueError
    # Standalone file export requires a private POSIX descriptor. The chart's
    # in-memory observer on Windows never needs this file entry point.
    if os.name != 'posix' or not hasattr(os, 'fchmod'):
        raise NotImplementedError('private POSIX output unavailable')
    worker = sys.modules['network_worker']
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w', encoding='ascii') as stream:
        os.fchmod(fd, 0o600)
        write_report(worker, stream)


if __name__ == '__main__':
    try:
        main()
    except Exception:
        sys.exit('Recovery chart failed')
