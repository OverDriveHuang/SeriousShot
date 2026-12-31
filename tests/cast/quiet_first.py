"""Single opt-in adapter for the isolated macOS silent chart test only.

In a new copy of CastTest, rename Resources/cast/worker.py to
network_worker.py and copy this file as Resources/cast/worker.py. Do not
install this adapter in an app. The normal viewer and the normal LAN route
check, timeout, second connection, pin and approval remain in effect.
No system network settings are changed.
"""
import asyncio
from contextlib import asynccontextmanager
import network_worker as worker

original = worker.dial
initial = True


@asynccontextmanager
async def quiet_first(interface, target, kind, seen):
    global initial
    if initial:
        initial = False
        if kind != 'tcp' or not target.udp:
            raise ValueError('requires an invitation with TCP and QUIC')
        # Consume the first attempt without touching a network socket. The
        # native parent independently checks its own neighbor cache on timeout.
        await asyncio.sleep(worker.ATTEMPT + 1)
        raise AssertionError('network deadline failed')
    async with original(interface, target, kind, seen) as link:
        yield link


if __name__ == '__main__':
    worker.dial = quiet_first
    asyncio.run(worker.main())
