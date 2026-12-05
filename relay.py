#!/usr/bin/env python3
# Standalone eight-player + Scud Plus Secret Cars relay. GPL-3.0-or-later.
# One file, Python3.9+/PyPy3, standard library only. No sibling modules needed.
# Run: pypy3 relay.py --bind 0.0.0.0 --port 1970 --tick-rate 20
# Same protocol/game identities/nonverbose core as the matching client release.

"""GUI-lobby exact dayto2pe / daytona2 / scud / scudplus (8 and 16 player) / srally2 / lemans24 / dirtdvls async relay. Python 3.9+, standard library only.

Clients: supermodel -relay=HOST:1970 opens the Online GUI.
The lobby master presses Start Link.
Use a trusted VPN/firewall. See Docs/OnlineLobbies.md.

--latency-ms / --jitter-ms add fake one-way latency to relayed game traffic,
useful for testing prediction and net-board behaviour without real distance.
--tick-rate configures the game update rate (5-60 Hz, default 60) sent to
connected emulators so cabinets pace ring updates instead of spamming 60 Hz.
"""
import argparse
import asyncio
import contextlib
import gc
import os
import random
import socket
import struct
import subprocess
import sys
import time

VERSION = 1
_WINMM_HIGH_RES = False
GUID = 0x5BF177DA34875  # legacy export, kept for existing Daytona launchers/tests
INDY500_GUID = 0x5BF177DA3487E
INDY500_MAX_CABINETS = 8
SRALLYC_GUID = 0x5BF177DA3487F
SRALLYC_MAX_CABINETS = 4
SRALLYC_PAYLOAD = 0x0E00 + 1  # verified Twin/DX Revision C native frame
SRALLYC_POSE_HELLO = b'Supermodel SRALLYC SRP1'
SRALLYC_POSE_WIRE = 240  # render-only pose with bounded native row anchors
DAYTONA_GUID = 0x5BF177DA34880
DAYTONA_MAX_CABINETS = 8
DAYTONA_PAYLOAD = 0x0e00 + 1  # original Model 2 Rev A, native data/FF/FE/FC
DAYTONA_POSE_HELLO = b'Supermodel DAYTONA DYP1'
DAYTONA_POSE_WIRE = 224
SGT24H_GUID = 0x5BF177DA34881
SGT24H_POSE_HELLO = b'Supermodel SGT24H SGP1'
SGT24H_POSE_WIRE = 960
SGT24H_MAX_CABINETS = 4
SGT24H_PAYLOAD = 0x0e00 + 1
MODEL2_NATIVE_GUIDS = frozenset((INDY500_GUID, SRALLYC_GUID, DAYTONA_GUID, SGT24H_GUID))
# Keep RLJ2 and the native data/FC ring. A new board-channel HEL1 opts in
# to opaque, one-datagram presentation bundles on the existing UDP lane.
INDY500_POSE_HELLO = b'Supermodel INDY500 IPU1'
INDY500_POSE_WIRE = 116  # 20-byte race/tick header + eight 12-byte poses
INDY500_RACE_HELLO = b'Supermodel INDY500 IRU1'
INDY500_RACE_WIRE = 180  # 20-byte race/tick header + eight native 20-byte motion/state records
INDY500_PAYLOAD = 0x0E00 + 1  # same size for FF, FE, FC and cabinet data
def _repo_version():
    """Return (version_string, short_hash) for the supermodel-online repo."""
    try:
        d = os.path.dirname(os.path.abspath(__file__))
        h = subprocess.check_output(["git","rev-parse","--short","HEAD"],
                                    cwd=d, stderr=subprocess.DEVNULL, timeout=5).decode().strip()
        dt = subprocess.check_output(["git","show","-s","--format=%cd","--date=format:%Y%m%d","HEAD"],
                                     cwd=d, stderr=subprocess.DEVNULL, timeout=5).decode().strip()
        return f"0.4-{dt}-git-{h}", h
    except Exception:
        return None, None

REPO_VERSION, REPO_HASH = _repo_version()

GAMES = {GUID: ("dayto2pe", 848), 0x5BF177DA34876: ("scud", 1024),
         0x5BF177DA34877: ("scudplus", 1024), 0x5BF177DA34878: ("daytona2", 848),
         0x5BF177DA34879: ("srally2", 2048), 0x5BF177DA3487B: ("srally2_8p", 2048), 0x5BF177DA3487A: ("lemans24", 3264),
         0x5BF177DA3487C: ("dirtdvls", 3584), 0x5BF177DA3487D: ("scudplus_16", 1024),
         INDY500_GUID: ("indy500", INDY500_PAYLOAD), SRALLYC_GUID: ("srallyc", SRALLYC_PAYLOAD), DAYTONA_GUID: ("daytona", DAYTONA_PAYLOAD), SGT24H_GUID: ("sgt24h", SGT24H_PAYLOAD)}
GAME_MAX_PLAYERS = {"daytona2": 16, "dayto2pe": 16, "srally2": 4, "srally2_8p": 8, "lemans24": 6, "dirtdvls": 4, "scudplus_16": 16, "indy500": INDY500_MAX_CABINETS, "srallyc": SRALLYC_MAX_CABINETS, "daytona": DAYTONA_MAX_CABINETS, "sgt24h": SGT24H_MAX_CABINETS}
MAX_PLAYERS = 8
MAX_FRAME_SIZE = 3640  # Model 3: dirtdvls 3584 + 8 + 48; INDY 500: 3585 + 8
MIN_TICK_RATE = 5
MAX_TICK_RATE = 60
DEFAULT_TICK_RATE = 60
WRITE_HIGH_WATER = 262144
WRITE_LOW_WATER = 65536
STALL_TIMEOUT_SEC = 30.0

HEADER = struct.Struct('<I4s')
HEADER_U32 = struct.Struct('<II')
_UNPACK_U32 = HEADER_U32.unpack_from
JOIN = struct.Struct('<II16sQ')
READY = struct.Struct('<IIII')
TICK_RATE = struct.Struct('<II')

NBD1_ID = int.from_bytes(b'NBD1', 'little')
IRP1_ID = int.from_bytes(b'IRP1', 'little')
INDY_PAIR_MIN = HEADER.size + INDY500_MAX_CABINETS + 1 + 2
INDY_PAIR_MAX = HEADER.size + INDY500_MAX_CABINETS + 1 + INDY500_PAYLOAD + 1
PIN1_ID = int.from_bytes(b'PIN1', 'little')
PON1_ID = int.from_bytes(b'PON1', 'little')

# Star fan-out of the TCP ring (timed-segment games whose segments are not
# accumulated hop by hop). The relay delivers each cabinet's segment to every
# other cabinet directly, with the hop count each receiver would have seen on
# the ring, and sends the origin its echo at once. Sega Rally 2 is included:
# its barriers need every segment of every slot to reach the game in order,
# which the client's publication rule guarantees regardless of the transport.
STAR_GAMES = frozenset(('dayto2pe', 'daytona2', 'scud', 'scudplus', 'scudplus_16', 'lemans24', 'srally2', 'srally2_8p', 'dirtdvls'))
STAR = struct.Struct('<II')  # version, flags (1 = fan-out active)
TIMED_HEADER = struct.Struct('<IHHIIQQQQ')  # magic, version, header size, segment size, hops, source, last hop send, age, uncertainty
TIMED_MAGIC = 0x31544d44
TIMED_MAX_AGE_US = 10000000
TIMED_MAX_UNCERTAINTY_US = 60000000
PING = struct.Struct('<Q')
PONG = struct.Struct('<QQ')
STAR_PING_INTERVAL = 1.0


def _enable_winmm_high_res():
    global _WINMM_HIGH_RES
    if sys.platform == 'win32' and not _WINMM_HIGH_RES:
        with contextlib.suppress(Exception):
            import ctypes
            ctypes.windll.winmm.timeBeginPeriod(1)
            _WINMM_HIGH_RES = True


def tune_socket(writer):
    """Enable low-delay TCP options on a relay transport socket (best-effort)."""
    sock = writer.get_extra_info('socket')
    if sock is None:
        return
    with contextlib.suppress(OSError, AttributeError):
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    with contextlib.suppress(OSError, AttributeError):
        # IPTOS_LOWDELAY (0x10) helps home routers / Wi-Fi prioritize small 60 Hz frames.
        if sock.family == socket.AF_INET:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, 0x10)
    for opt in (getattr(socket, 'SO_SNDBUF', None), getattr(socket, 'SO_RCVBUF', None)):
        if opt is not None:
            with contextlib.suppress(OSError):
                if sock.getsockopt(socket.SOL_SOCKET, opt) < WRITE_HIGH_WATER:
                    sock.setsockopt(socket.SOL_SOCKET, opt, WRITE_HIGH_WATER)


def nbd1_wire_sizes(guid):
    """Exact NBD1 lengths including the net protocol header, for either forwarder."""
    native = GAMES[guid][1] + HEADER.size
    if guid in MODEL2_NATIVE_GUIDS:
        return frozenset((native,))
    return frozenset((8, 9, 10, 16, 56, 64, native, native + TIMED_HEADER.size))


def frame(kind, payload=b''):
    return HEADER.pack(8 + len(payload), kind) + payload


async def read_frame(reader):
    header = await reader.readexactly(8)
    size, kind = HEADER.unpack(header)
    if not 8 <= size <= MAX_FRAME_SIZE:
        raise ValueError('invalid frame size')
    body = await reader.readexactly(size - 8)
    return kind, body, header + body


class Latency:
    """Fake one-way latency applied to relayed game traffic (0 ms = off).

    Frames are delayed individually from their arrival time instead of sleeping
    inside the read loop: pausing the read loop would throttle the sender rather
    than emulate distance. Pipelined frames therefore keep their spacing and all
    arrive one latency later, and the round-trip time the cabinets measure is
    roughly twice the configured value (once per direction).
    """

    MAX_BACKLOG = 4096  # frames buffered per direction; overflow fails the room

    def __init__(self, latency_ms=0, jitter_ms=0):
        self.latency_ms = max(0, int(latency_ms))
        self.jitter_ms = max(0, int(jitter_ms))
        self.rng = random.Random()
        if self.latency_ms or self.jitter_ms:
            _enable_winmm_high_res()

    @property
    def enabled(self):
        return bool(self.latency_ms or self.jitter_ms)

    def sample(self):
        """One-way delay in seconds; jitter is uniform and never negative."""
        if not self.jitter_ms:
            return self.latency_ms / 1000
        return max(0, self.latency_ms + self.rng.randint(-self.jitter_ms, self.jitter_ms)) / 1000

    def describe(self):
        text = f'{self.latency_ms} ms one-way per direction'
        if self.jitter_ms:
            text += f', +/-{self.jitter_ms} ms random jitter'
        return text


class FastChannelProtocol(asyncio.Protocol):
    """Zero-coroutine game-frame forwarder friendly to both CPython and PyPy3 JIT.

    Once a game channel finishes its 2-frame RLJ1/RLJ2 handshake, swapping its
    transport protocol to FastChannelProtocol removes StreamReader/StreamWriter
    coroutines, per-packet Task/TimerHandle allocations (`wait_for(drain)`), and
    per-packet `header + body` byte copies from the 60 Hz * N^2 hot path.
    """

    __slots__ = (
        'room', 'transport', 'orig_proto', 'done', 'loop',
        '_buf', 'peer_write', 'inbound_peer', 'backlog_put',
        'fast1', 'fast2', 'valid_nbd1', '_stall_timer', 'star', 'cabinet',
    )

    def __init__(self, room, transport, orig_proto, loop):
        self.room = room
        self.transport = transport
        self.orig_proto = orig_proto
        self.loop = loop
        self.done = loop.create_future()
        self._buf = bytearray()
        self.peer_write = None
        self.inbound_peer = None
        self.backlog_put = None
        self.fast1 = 0
        self.fast2 = 0
        self.valid_nbd1 = frozenset()
        self._stall_timer = None
        self.star = False  # this is a cabinet's segment channel in a star room
        self.cabinet = -1

    def _fail(self, exc):
        if self._stall_timer is not None:
            self._stall_timer.cancel()
            self._stall_timer = None
        if not self.done.done():
            self.done.set_exception(exc)
        self.transport.close()

    def bind_peer(self, peer_transport, fast1, fast2, valid_nbd1, backlog=None):
        self.peer_write = peer_transport.write
        self.fast1 = fast1
        self.fast2 = fast2
        self.valid_nbd1 = valid_nbd1
        self.backlog_put = backlog.put_nowait if backlog is not None else None

    def data_received(self, data):
        if not data or self.done.done():
            return
        room = self.room
        buf = self._buf
        peer_write = self.peer_write
        active = room.started and peer_write is not None and not room.failed
        # Fast zero-copy path: no partial leftover bytes, fake-latency off, no star routing.
        if not buf and self.backlog_put is None and not self.star:
            n = len(data)
            offset = 0
            fast1 = self.fast1
            fast2 = self.fast2
            valid_nbd1 = self.valid_nbd1
            while n - offset >= 8:
                size, kind_u32 = _UNPACK_U32(data, offset)
                if not 8 <= size <= MAX_FRAME_SIZE:
                    self._fail(ValueError('invalid frame size'))
                    return
                if not active:
                    if offset + size <= n:
                        self._fail(ValueError('traffic before authorized lobby start'))
                        return
                    break
                if not ((kind_u32 == NBD1_ID and (size == fast1 or size == fast2 or size in valid_nbd1))
                        or (kind_u32 == IRP1_ID and room.indy_race_udp and INDY_PAIR_MIN <= size <= INDY_PAIR_MAX)
                        or (kind_u32 == PIN1_ID and size == 16)
                        or (kind_u32 == PON1_ID and size == 24)):
                    self._fail(ValueError('invalid relay data message'))
                    return
                if offset + size > n:
                    break
                offset += size
            if offset == n:
                peer_write(data)
                return
            if offset > 0:
                with memoryview(data) as mv:
                    peer_write(mv[:offset])
                    buf.extend(mv[offset:])
            else:
                buf.extend(data)
            return

        # Buffered / split-segment or fake-latency path.
        buf.extend(data)
        n = len(buf)
        offset = 0
        fast1 = self.fast1
        fast2 = self.fast2
        valid_nbd1 = self.valid_nbd1
        backlog_put = self.backlog_put
        star = self.star
        now = time.monotonic() if backlog_put is not None else 0.0
        ring_start = 0  # frames in buf[ring_start:offset] still travel the ring
        while n - offset >= 8:
            size, kind_u32 = _UNPACK_U32(buf, offset)
            if not 8 <= size <= MAX_FRAME_SIZE:
                self._fail(ValueError('invalid frame size'))
                return
            if offset + size > n:
                break
            if not active:
                self._fail(ValueError('traffic before authorized lobby start'))
                return
            if not ((kind_u32 == NBD1_ID and (size == fast1 or size == fast2 or size in valid_nbd1))
                        or (kind_u32 == IRP1_ID and room.indy_race_udp and INDY_PAIR_MIN <= size <= INDY_PAIR_MAX)
                    or (kind_u32 == PIN1_ID and size == 16)
                    or (kind_u32 == PON1_ID and size == 24)):
                self._fail(ValueError('invalid relay data message'))
                return
            if star and (kind_u32 == PON1_ID or (kind_u32 == NBD1_ID and size == fast1)):
                with memoryview(buf) as mv:
                    try:
                        deliveries = room.star_route(self.cabinet, kind_u32, mv[offset:offset + size])
                    except ValueError as exc:
                        self._fail(exc)
                        return
                if deliveries is not None:
                    if backlog_put is None:
                        if ring_start < offset:
                            with memoryview(buf) as mv:
                                peer_write(mv[ring_start:offset])
                        for write, packet in deliveries:
                            write(packet)
                    else:
                        try:
                            backlog_put((now, deliveries))
                        except asyncio.QueueFull:
                            self._fail(ValueError('fake-latency backlog overflow'))
                            return
                    offset += size
                    ring_start = offset
                    continue
            if backlog_put is not None:
                try:
                    with memoryview(buf) as mv:
                        backlog_put((now, bytes(mv[offset:offset + size])))
                except asyncio.QueueFull:
                    self._fail(ValueError('fake-latency backlog overflow'))
                    return
            offset += size

        if offset > 0:
            if backlog_put is None and ring_start < offset:
                with memoryview(buf) as mv:
                    peer_write(mv[ring_start:offset])
            if offset == n:
                buf.clear()
            else:
                del buf[:offset]

    def pause_writing(self):
        # Outbound socket buffer to THIS cabinet filled past WRITE_HIGH_WATER;
        # pause reading from the cabinet feeding us until kernel buffer drains.
        # In a star room every cabinet feeds this one.
        if self.room.star_active:
            self.room.star_pause(self)
        else:
            upstream = self.inbound_peer
            if upstream is not None and upstream.transport is not None:
                upstream.transport.pause_reading()
        if self._stall_timer is None:
            self._stall_timer = self.loop.call_later(
                STALL_TIMEOUT_SEC, self._on_write_stall)

    def resume_writing(self):
        if self._stall_timer is not None:
            self._stall_timer.cancel()
            self._stall_timer = None
        if self.room.star_active:
            self.room.star_resume(self)
        else:
            upstream = self.inbound_peer
            if upstream is not None and upstream.transport is not None:
                upstream.transport.resume_reading()

    def _on_write_stall(self):
        self._stall_timer = None
        self.room.fail('peer write stalled for 30s')
        self._fail(TimeoutError('peer write stalled'))

    def eof_received(self):
        if not self.done.done():
            self.done.set_exception(asyncio.IncompleteReadError(bytes(self._buf), 8))
        return False

    def connection_lost(self, exc):
        if self._stall_timer is not None:
            self._stall_timer.cancel()
            self._stall_timer = None
        if not self.done.done():
            if exc is not None:
                self.done.set_exception(exc)
            else:
                self.done.set_exception(asyncio.IncompleteReadError(bytes(self._buf), 8))
        if self.orig_proto is not None:
            with contextlib.suppress(Exception):
                self.orig_proto.connection_lost(exc)


class Channel:
    __slots__ = ('reader', 'writer', 'hello', 'number', 'peer', 'backlog', 'proto', 'hybrid', 'indy_race', 'cabinet')

    def __init__(self, reader, writer, hello, number):
        self.reader, self.writer = reader, writer
        self.hello, self.number = hello, number
        self.peer = None
        self.cabinet = -1
        self.backlog = None  # asyncio.Queue of (arrival, frame) when latency faking is on
        self.proto = None
        self.hybrid = self.indy_race = False



# ---- adaptive tick rate (mirror of Src/Network/Online/AdaptiveTickRate.h) ------
# The relay lowers a room's update tick rate while the link or the relay is
# congested and restores it after the link has been clean for a while. Only
# rooms whose every member advertised lobby HELLO bit 8 adapt; they get RLT2
# before RLA1 and mid-session RLT1 messages on their first channel.
ADAPTIVE_CAPABILITY = 8
VIDEO_CAPABILITY = 256  # understands room option bit 1024 (Video60) and runs the room's emulated video rate
VIDEO60_OPTION = 1024
QUEUE_DELAY_THRESHOLD_US = 40000
LOSS_THRESHOLD_PERCENT = 5
ADAPTIVE_TICK = struct.Struct('<IIII')  # version, flags, cap, floor


class DelayMeter:
    """One-way delay without synchronized clocks: queueing = delay - running minimum."""
    __slots__ = ('baseline', 'window')

    def __init__(self):
        self.baseline = None
        self.window = []

    def note(self, delay_us):
        if self.baseline is None or delay_us < self.baseline:
            self.baseline = delay_us
        if len(self.window) < 4096:
            self.window.append(delay_us - self.baseline)

    def close(self):
        p50 = 0
        if self.window:
            self.window.sort()
            p50 = self.window[len(self.window) // 2]
            self.window = []
        if self.baseline is not None:
            self.baseline += 250
        return p50


class LossMeter:
    __slots__ = ('seen', 'last', 'expected', 'received')

    def __init__(self):
        self.seen, self.last, self.expected, self.received = False, 0, 0, 0

    def note(self, seq):
        if not self.seen:
            self.seen, self.last, self.expected, self.received = True, seq, 1, 1
            return
        gap = (seq - self.last) & 0xffffffff
        if gap == 0 or gap > 0x80000000:
            self.received += 1
            return
        self.expected += gap
        self.received += 1
        self.last = seq

    def close_percent(self):
        percent = 0
        if self.expected >= 10 and self.received < self.expected:
            percent = (self.expected - self.received) * 100 // self.expected
        self.expected = self.received = 0
        return percent


class AdaptiveTickRate:
    LADDER = (60, 45, 30, 24, 20, 15, 12, 10)
    CONGESTED_SECONDS, CLEAN_SECONDS = 2, 20
    DOWN_DWELL, UP_DWELL = 3.0, 20.0

    def __init__(self, cap):
        self.cap = self.current = max(MIN_TICK_RATE, min(MAX_TICK_RATE, int(cap)))
        self.floor = min(10, self.cap)
        self.congested = self.clean = 0
        self.last_change = None

    @classmethod
    def lower(cls, rate, floor):
        best = floor
        for step in cls.LADDER:
            if floor <= step < rate and step > best:
                best = step
        return min(best, rate)

    @classmethod
    def higher(cls, rate, cap):
        best = cap
        for step in cls.LADDER:
            if rate < step <= cap and step < best:
                best = step
        return max(best, rate)

    def update(self, congested, now):
        """Once per second; True when self.current changed."""
        if congested:
            self.clean = 0
            self.congested += 1
            if (self.congested >= self.CONGESTED_SECONDS and self.current > self.floor
                    and (self.last_change is None or now - self.last_change >= self.DOWN_DWELL)):
                self.current, self.last_change, self.congested = self.lower(self.current, self.floor), now, 0
                return True
            return False
        self.congested = 0
        self.clean += 1
        if (self.clean >= self.CLEAN_SECONDS and self.current < self.cap
                and (self.last_change is None or now - self.last_change >= self.UP_DWELL)):
            self.current, self.last_change, self.clean = self.higher(self.current, self.cap), now, 0
            return True
        return False

class Room:
    def __init__(self, log=print, latency_ms=0, jitter_ms=0, tick_rate=DEFAULT_TICK_RATE, on_change=None, can_gc=None):
        tick_rate = int(tick_rate)
        if not MIN_TICK_RATE <= tick_rate <= MAX_TICK_RATE:
            raise ValueError(f'tick_rate must be {MIN_TICK_RATE}-{MAX_TICK_RATE}')
        self.guid = None
        self.players = {}  # insertion order is cabinet order; nonce joins two sockets
        self.started = False
        self.failed = False
        self.tasks = set()
        self.pumps = set()
        self.connections = set()
        self.log = log
        self.latency = Latency(latency_ms, jitter_ms)
        self.tick_rate = tick_rate
        self.on_change = on_change
        self.can_gc = can_gc
        self.udp = None
        self.udp_sessions = []
        self.indy_race_udp = False
        self.star = False  # every member's GUI advertised star fan-out (set by the lobby)
        self.star_active = False
        self.star_players = []
        self.star_writes = []  # cabinet index -> write() of its receive channel
        self.star_clocks = {}  # cabinet index -> [(offset_us, rtt_us, relay_time_us)] window
        self.star_pings = {}  # ping send time -> cabinet index
        self.star_stalled = set()
        self.star_timer = None
        # Fan-out opens once every cabinet has originated a segment, i.e. has
        # finished the ring handshake; earlier segments wait in arrival order.
        self.star_open = False
        self.star_seen = set()
        self.star_held = []
        # Adaptive tick rate (every member advertised it; see AdaptiveTickRate).
        self.adaptive = False
        self.adaptive_ctl = None
        self.adaptive_timer = None
        self.adaptive_due = 0.0
        self.adaptive_stall_at = {}
        self.adaptive_stall = 0.0
        self.adaptive_changes = 0
        # Test aid: treat the room as congested during [start+from, start+to) seconds.
        self.adaptive_simulate = None
        self.adaptive_started = 0.0

    def _notify(self):
        if self.on_change is not None:
            self.on_change()

    def status(self):
        self.log('GAME ' + (GAMES[self.guid][0] if self.guid else 'not selected; first cabinet selects exact ROM'))
        self.log('ROOM ' + ('RUNNING' if self.started and not self.failed else 'RESET REQUIRED' if self.failed else 'WAITING'))
        for i, channels in enumerate(self.players.values()):
            self.log(f'  cabinet {i+1}: {"MASTER" if i == 0 else "SLAVE"}, car {i+1}, channels {len(channels)}/2')
        if not self.players:
            self.log('  no cabinets connected')

    async def start(self):
        if self.started or self.failed:
            self.log('Cannot link: create a new lobby and restart clients first.')
            return False
        max_players = GAME_MAX_PLAYERS.get(GAMES[self.guid][0], MAX_PLAYERS) if self.guid in GAMES else MAX_PLAYERS
        if not 1 <= len(self.players) <= max_players or any(len(c) != 2 for c in self.players.values()):
            self.log(f'Cannot start: need 1-{max_players} cabinets, each with both channels connected.')
            return False
        players = list(self.players.values())
        indy = self.guid == INDY500_GUID
        model2 = self.guid in MODEL2_NATIVE_GUIDS
        fast2 = GAMES[self.guid][1] + HEADER.size
        fast1 = 0 if model2 else fast2 + TIMED_HEADER.size
        valid_nbd1 = nbd1_wire_sizes(self.guid)
        # Preserve empty UDP state for old/opted-out INDY rooms.
        rally_pose = self.guid == SRALLYC_GUID and all(p[0].hybrid for p in players)
        daytona_pose = self.guid == DAYTONA_GUID and all(p[0].hybrid for p in players)
        sgt_pose = self.guid == SGT24H_GUID and all(p[0].hybrid for p in players)
        udp = self.udp if not model2 or rally_pose or daytona_pose or sgt_pose or (indy and any(p[0].hybrid for p in players)) else None
        self.indy_race_udp = bool(indy and udp is not None and all(p[0].indy_race for p in players))
        adaptive = not model2 and self.adaptive

        # Wire all peers and queue ALL greetings before yielding. Peer greetings,
        # Ping/Pong and board bytes retain their end-to-end meaning and ordering.
        # Model 2's master sends FE with ID=N, then each slave decrements
        # it. Route Model 2 as 1 -> N -> ... -> 2 -> 1 so each native ID equals
        # its lobby slot, independently of the order the sockets arrived in.
        # Keep RLA1/roster/chat indices and Model 3's ring unchanged.
        step = -1 if model2 else 1
        for i, channels in enumerate(players):
            channels[0].peer = players[(i + step) % len(players)][1]
            channels[1].peer = players[(i - step) % len(players)][0]

        use_latency = self.latency.enabled
        if use_latency:
            for channels in players:
                for channel in channels.values():
                    channel.backlog = asyncio.Queue(maxsize=Latency.MAX_BACKLOG)

        self.star_active = self.star and GAMES[self.guid][0] in STAR_GAMES
        self.star_players = players if self.star_active else []
        self.star_writes = [p[1].writer.transport.write for p in players] if self.star_active else []
        self.star_clocks, self.star_pings, self.star_stalled = {}, {}, set()
        self.star_open, self.star_seen, self.star_held = False, set(), []
        for i, channels in enumerate(players):
            for channel in channels.values():
                channel.cabinet = i
                if channel.proto is not None:
                    channel.proto.cabinet = i
                    channel.proto.star = self.star_active and channel.number == 0

        for channels in players:
            for channel in channels.values():
                peer = channel.peer
                peer_transport = peer.writer.transport
                with contextlib.suppress(Exception):
                    peer_transport.set_write_buffer_limits(high=WRITE_HIGH_WATER, low=WRITE_LOW_WATER)
                if channel.proto is not None:
                    channel.proto.bind_peer(peer_transport, fast1, fast2, valid_nbd1, channel.backlog)
                    if peer.proto is not None:
                        peer.proto.inbound_peer = channel.proto

        # Sweep handshake/lobby allocations right before link activation when no
        # other race room is actively streaming, minimizing in-race GC pauses.
        if self.can_gc is None or self.can_gc():
            gc.collect(0)

        self.started = True
        udp_sessions = udp.register(self, players) if udp is not None else [None] * len(players)
        tick_pkt = frame(b'RLT1', TICK_RATE.pack(VERSION, self.tick_rate)) if not model2 and self.tick_rate != DEFAULT_TICK_RATE else b''
        if adaptive:
            self.adaptive_ctl = AdaptiveTickRate(self.tick_rate)
            tick_pkt += frame(b'RLT2', ADAPTIVE_TICK.pack(VERSION, 1, self.adaptive_ctl.cap, self.adaptive_ctl.floor))
        star_pkt = frame(b'RLS1', STAR.pack(VERSION, 1)) if self.star_active else b''
        for i, channels in enumerate(players):
            for number, channel in channels.items():
                udp_pkt = b''
                if number == 0 and udp_sessions[i] is not None:
                    udp_kind, udp_config = udp.config(self, udp_sessions, i)
                    udp_pkt = frame(udp_kind, udp_config)
                channel.writer.write(channel.peer.hello + tick_pkt + star_pkt + udp_pkt + frame(b'RLA1', READY.pack(VERSION, i, len(players), number)))
            if indy:
                self.log(f'INDY 500: relay slot {i+1}/{len(players)}; native {"MASTER" if i==0 else "SLAVE"} / CABINET ID {i+1}.')
            elif self.guid == SRALLYC_GUID:
                self.log(f'Sega Rally Championship: relay slot {i+1}/{len(players)}; native CAR {i+1}.')
            else:
                self.log(f'ASSIGN cabinet={i+1} role={"MASTER" if i==0 else "SLAVE"} car={i+1}')
        try:
            for p in players:
                for c in p.values():
                    if c.proto is None:
                        await asyncio.wait_for(c.writer.drain(), 10)
        except (OSError, asyncio.TimeoutError):
            self.fail('start delivery failed')
            return False
        if use_latency:
            # One delivery pump per direction so the read loops stay responsive
            # and pipelined frames keep their original spacing.
            for channels in players:
                for channel in channels.values():
                    task = asyncio.create_task(self.pump(channel))
                    task.add_done_callback(self.pumps.discard)
                    self.pumps.add(task)
            self.log(f'FAKE LATENCY active for this session: {self.latency.describe()}')
        if not indy and self.tick_rate != DEFAULT_TICK_RATE:
            self.log(f'TICK RATE active for this session: {self.tick_rate} Hz')
        if adaptive:
            self.adaptive_started = time.monotonic()
            self.adaptive_due = self.adaptive_started + 1.0
            self.adaptive_timer = asyncio.get_running_loop().call_later(1.0, self.adaptive_tick)
            self.log(f'ADAPTIVE TICK RATE active for this session: ceiling {self.adaptive_ctl.cap} Hz, floor {self.adaptive_ctl.floor} Hz')
        if self.star_active:
            self.star_tick()
            self.log('STAR FAN-OUT active for this session: ring segments delivered to every cabinet directly')
        if self.indy_race_udp:
            self.log('INDY 500 race UDP negotiated: native movement snapshots + ordered TCP control and fallback')
        if rally_pose and udp is not None:
            self.log('Sega Rally Championship: optional pose UDP negotiated; full native TCP ring retained')
        self.log(f'STARTED {len(players)} cabinets; no late joins or live master migration')
        return True

    # ---- adaptive tick rate -------------------------------------------------
    def adaptive_tick(self):
        """Once per second: close the congestion window, step the ladder, announce."""
        self.adaptive_timer = None
        if not self.adaptive or not self.started or self.failed or self.adaptive_ctl is None:
            return
        now = time.monotonic()
        late = now - self.adaptive_due  # the relay itself running behind
        congested = late >= 0.25
        for s in self.udp_sessions:
            if s is None:
                continue
            if s.uplink_delay.close() >= QUEUE_DELAY_THRESHOLD_US or s.uplink_loss.close_percent() >= LOSS_THRESHOLD_PERCENT:
                congested = True
            if s.feedback_at and now - s.feedback_at < 3.0 and (s.feedback_queue_ms * 1000 >= QUEUE_DELAY_THRESHOLD_US or s.feedback_loss >= LOSS_THRESHOLD_PERCENT):
                congested = True
        # TCP: a cabinet whose receive channel has stayed above the low-water mark
        # for 300 ms is not draining what the ring/relay sends it.
        for index, channels in enumerate(self.players.values()):
            for channel in channels.values():
                transport = channel.writer.transport
                backlog = 0 if transport.is_closing() else transport.get_write_buffer_size()
                key = (index, channel.number)
                if backlog > WRITE_LOW_WATER:
                    since = self.adaptive_stall_at.setdefault(key, now)
                    if now - since >= 0.3:
                        congested = True
                else:
                    self.adaptive_stall_at.pop(key, None)
        if self.adaptive_simulate is not None:
            lo, hi = self.adaptive_simulate
            if lo <= now - self.adaptive_started < hi:
                congested = True
        if self.adaptive_ctl.update(congested, now):
            self.tick_rate = self.adaptive_ctl.current
            self.adaptive_changes += 1
            for s in self.udp_sessions:
                if s is not None:
                    s.rate = (relay_udp.MAX_ENCODED + 3 * relay_udp.HEADER.size) * self.tick_rate  # bundled module, bound at startup
            pkt = frame(b'RLT1', TICK_RATE.pack(VERSION, self.tick_rate))
            for channels in self.players.values():
                channel = channels.get(0)
                if channel is not None and not channel.writer.is_closing():
                    with contextlib.suppress(OSError, RuntimeError):
                        channel.writer.write(pkt)
            self.log(f'TICK RATE {"lowered" if congested else "restored"} to {self.tick_rate} Hz '
                     f'({"congestion" if congested else "link clean"}; ceiling {self.adaptive_ctl.cap} Hz)')
        self.adaptive_due += 1.0
        self.adaptive_timer = asyncio.get_running_loop().call_later(max(0.05, self.adaptive_due - time.monotonic()), self.adaptive_tick)

    # ---- star fan-out -------------------------------------------------------
    @staticmethod
    def star_now():
        return time.monotonic_ns() // 1000

    def star_tick(self):
        """Ping every cabinet so the relay can translate segment timestamps between clocks."""
        self.star_timer = None
        if not self.star_active or self.failed:
            return
        now = self.star_now()
        for send_time in [t for t in self.star_pings if now - t > 10000000]:
            del self.star_pings[send_time]
        for i, channels in enumerate(self.star_players):
            send_time = now + i  # distinct per cabinet, still within the clock window
            self.star_pings[send_time] = i
            transport = channels[0].writer.transport
            if not transport.is_closing():
                transport.write(frame(b'PIN1', PING.pack(send_time)))
        self.star_timer = asyncio.get_running_loop().call_later(STAR_PING_INTERVAL, self.star_tick)

    def star_clock(self, cabinet):
        """Lowest-RTT recent sample of (cabinet clock - relay clock, rtt, taken at), or None."""
        window = self.star_clocks.get(cabinet)
        if not window:
            return None
        return min(window, key=lambda sample: sample[1])

    def star_route(self, cabinet, kind_u32, view):
        """Handle one frame from a cabinet's segment channel in a star room.

        Returns None if the frame travels the ring as usual, or the list of
        (write, packet) deliveries that replace it.
        """
        now = self.star_now()
        if kind_u32 == PON1_ID:
            send_time, receive_time = PONG.unpack_from(view, 8)
            if self.star_pings.get(send_time) != cabinet:
                return None  # answers the downstream cabinet's own ping
            del self.star_pings[send_time]
            rtt = now - send_time
            if rtt < 0 or rtt > 2000000 or receive_time > 0x7fffffffffffffff:
                return []
            window = self.star_clocks.setdefault(cabinet, [])
            window.append((receive_time - (send_time + rtt // 2), rtt, now))
            while len(window) > 8 or now - window[0][2] > 8000000:
                window.pop(0)
            return []
        magic, version, header_size, segment_size, hops, source, last_hop, age, uncertainty = TIMED_HEADER.unpack_from(view, 8)
        if magic != TIMED_MAGIC or version != 1 or header_size != 48 or segment_size + 56 != len(view) or hops != 0:
            raise ValueError('invalid timed segment for star fan-out')
        # Origin -> relay leg, mirroring Dayto2pe::AdvanceTimedSegment: translate
        # the origin's send time into the relay clock and add the elapsed time.
        clock = self.star_clock(cabinet)
        if clock is None:
            uncertainty = TIMED_MAX_UNCERTAINTY_US
        else:
            offset, rtt, taken = clock
            local_send = last_hop - offset
            if local_send < 0 or local_send > now + 15000 or now - local_send > TIMED_MAX_AGE_US:
                uncertainty = TIMED_MAX_UNCERTAINTY_US
            else:
                age = min(TIMED_MAX_AGE_US, age + max(0, now - local_send))
                uncertainty = min(TIMED_MAX_UNCERTAINTY_US,
                                  uncertainty + rtt // 2 + 1000 + (now - taken) // 10000 + max(0, local_send - now))
        count = len(self.star_players)
        head = bytes(view[:8])
        body = bytes(view[56:])
        deliveries = []
        for receiver in range(count):
            # The receiver dates the segment with its upstream neighbour's clock
            # (its ping/pong partner), so hand it the relay time in that clock.
            upstream = self.star_clock((receiver - 1) % count)
            if upstream is None or now + upstream[0] < 0:
                last, unc = now, TIMED_MAX_UNCERTAINTY_US
            else:
                last = now + upstream[0]
                unc = min(TIMED_MAX_UNCERTAINTY_US, uncertainty + upstream[1] // 2 + 1000 + (now - upstream[2]) // 10000)
            header = TIMED_HEADER.pack(magic, version, header_size, segment_size, (receiver - cabinet - 1) % count,
                                       source, last, age, unc)
            deliveries.append((self.star_writes[receiver], head + header + body))
        if not self.star_open:
            # On the ring a cabinet's first segment follows the handshake frames
            # on the same stream, so it can only reach cabinets that are done
            # with setup. Hold fan-out until every cabinet has sent a segment.
            self.star_seen.add(cabinet)
            if len(self.star_seen) < count:
                if len(self.star_held) >= 64 * count:
                    raise ValueError('star fan-out held too many segments before every cabinet finished setup')
                self.star_held.append(deliveries)
                return []
            self.star_open = True
            held, self.star_held = self.star_held, []
            deliveries = [delivery for earlier in held for delivery in earlier] + deliveries
        return deliveries

    def star_pause(self, proto):
        if not self.star_stalled:
            for channels in self.star_players:
                upstream = channels[0].proto
                if upstream is not None and upstream.transport is not None:
                    upstream.transport.pause_reading()
        self.star_stalled.add(proto)

    def star_resume(self, proto):
        self.star_stalled.discard(proto)
        if not self.star_stalled:
            for channels in self.star_players:
                upstream = channels[0].proto
                if upstream is not None and upstream.transport is not None and not upstream.transport.is_closing():
                    upstream.transport.resume_reading()

    def star_stop(self):
        if self.star_timer is not None:
            self.star_timer.cancel()
            self.star_timer = None
        self.star_active = False
        self.star_players, self.star_writes, self.star_stalled = [], [], set()

    async def pump(self, channel):
        """Deliver one direction's frames to the peer after the fake latency."""
        queue, last = channel.backlog, 0.0
        peer = channel.peer
        if peer is None:
            return
        peer_transport = peer.writer.transport
        peer_write = peer_transport.write
        sample = self.latency.sample
        try:
            while True:
                arrival, raw = await queue.get()
                target = arrival + sample()
                # Keep wire order even when jitter would reorder two frames.
                if target < last:
                    target = last
                else:
                    last = target
                now = time.monotonic()
                if target > now:
                    await asyncio.sleep(target - now)
                    now = time.monotonic()
                if self.failed or peer.writer.is_closing():
                    return
                # Coalesce any pipelined frames whose target time has also arrived.
                items = [raw]
                while not queue.empty():
                    next_arrival, _ = queue._queue[0]
                    next_target = next_arrival + sample()
                    if next_target < last:
                        next_target = last
                    if next_target > now:
                        break
                    last = next_target
                    items.append(queue.get_nowait()[1])
                # An item is either ring bytes for the peer or a star fan-out
                # list of (write, packet); wire order is kept either way.
                batch = None
                for item in items:
                    if isinstance(item, bytes):
                        if batch is None:
                            batch = bytearray(item)
                        else:
                            batch.extend(item)
                        continue
                    if batch is not None:
                        peer_write(bytes(batch))
                        batch = None
                    for write, packet in item:
                        write(packet)
                if batch is not None:
                    peer_write(bytes(batch))
                if peer_transport.get_write_buffer_size() > WRITE_HIGH_WATER:
                    await asyncio.sleep(0)
        except asyncio.CancelledError:
            return
        except (ConnectionError, asyncio.TimeoutError, OSError):
            self.fail('fake-latency delivery failed')

    def fail(self, reason):
        if self.failed:
            return
        self.failed = True
        if self.udp is not None:
            self.udp.unregister(self)
        self.stop_pumps()
        self.star_stop()
        if self.adaptive_timer is not None:
            self.adaptive_timer.cancel()
            self.adaptive_timer = None
        self.log(f'ROOM FAILED: {reason}. Create a new lobby and restart all clients.')
        err_pkt = frame(b'RLE1', struct.pack('<II', 5, 0))
        for channels in self.players.values():
            for c in channels.values():
                if not c.writer.is_closing():
                    with contextlib.suppress(OSError, RuntimeError):
                        c.writer.write(err_pkt)
                    c.writer.close()
        self._notify()

    def stop_pumps(self):
        for task in tuple(self.pumps):
            task.cancel()
        self.pumps.clear()

    async def reset(self):
        if self.udp is not None:
            self.udp.unregister(self)
        self.stop_pumps()
        self.star_stop()
        writers = [c.writer for channels in self.players.values() for c in channels.values()]
        self.players.clear()
        self.guid = None
        # Old handlers no longer own a roster entry, so their finally blocks
        # cannot fail or remove a newly joined room.
        self.started = self.failed = False
        for w in writers:
            w.close()
        self.log('ROOM CLEARED.')

    async def reject(self, writer, code):
        if not writer.is_closing():
            writer.write(frame(b'HEL1', b'Supermodel relay rejection') + frame(b'RLE1', struct.pack('<II', code, 0)))
            with contextlib.suppress(OSError, asyncio.TimeoutError):
                await asyncio.wait_for(writer.drain(), 2)
        writer.close()

    async def handle(self, reader, writer, initial=None):
        task = asyncio.current_task()
        self.tasks.add(task)
        self.connections.add(writer)
        nonce = channel = None
        try:
            if len(self.connections) > 48:  # two channels x 16 cabinets + bounded handshake headroom
                await self.reject(writer, 1)
                return
            tune_socket(writer)
            kind, hello_text, hello = initial[0] if initial is not None else await asyncio.wait_for(read_frame(reader), 10)
            if kind != b'HEL1':
                await self.reject(writer, 2)
                return
            kind, body, _ = initial[1] if initial is not None else await asyncio.wait_for(read_frame(reader), 10)
            if kind not in (b'RLJ1', b'RLJ3') or len(body) != JOIN.size:
                await self.reject(writer, 2)
                return
            version, number, nonce, guid = JOIN.unpack(body)
            if (version != VERSION or guid not in GAMES or (self.guid is not None and guid != self.guid)
                    or number not in (0, 1) or nonce == bytes(16) or (guid in MODEL2_NATIVE_GUIDS and kind != b'RLJ1')):
                await self.reject(writer, 2)
                return
            indy_race = guid == INDY500_GUID and hello_text == INDY500_RACE_HELLO
            hybrid = (kind == b'RLJ3' or indy_race or (guid == INDY500_GUID and hello_text == INDY500_POSE_HELLO)
                      or (guid == SRALLYC_GUID and hello_text == SRALLYC_POSE_HELLO)
                      or (guid == DAYTONA_GUID and hello_text == DAYTONA_POSE_HELLO)
                      or (guid == SGT24H_GUID and hello_text == SGT24H_POSE_HELLO))
            if self.started or self.failed:
                await self.reject(writer, 3)
                return
            if nonce not in self.players:
                max_players = GAME_MAX_PLAYERS.get(GAMES[guid][0], MAX_PLAYERS)
                if len(self.players) >= max_players:
                    await self.reject(writer, 1)
                    return
                self.players[nonce] = {}
            self.guid = guid
            channels = self.players[nonce]
            if number in channels:
                await self.reject(writer, 4)
                return
            if any(c.hybrid != hybrid or c.indy_race != indy_race for c in channels.values()):
                await self.reject(writer, 2)
                return
            channel = Channel(reader, writer, hello, number)
            channel.hybrid = hybrid
            channel.indy_race = indy_race
            transport = writer.transport
            if hasattr(transport, 'set_protocol') and hasattr(transport, 'get_protocol') and hasattr(reader, '_buffer'):
                loop = asyncio.get_running_loop()
                proto = FastChannelProtocol(self, transport, transport.get_protocol(), loop)
                channel.proto = proto
                channels[number] = channel
                position = list(self.players).index(nonce) + 1
                self.log(f'JOIN cabinet={position} channel={number} peer={writer.get_extra_info("peername")}')
                if len(channels) == 2:
                    self.log(f'READY cabinet={position}; waiting for all authorized lobby channels')
                    self._notify()
                leftover = bytes(reader._buffer)
                reader._buffer.clear()
                transport.set_protocol(proto)
                if leftover:
                    proto.data_received(leftover)
                await proto.done
                return

            # Fallback coroutine path for custom/mock transports without set_protocol.
            channels[number] = channel
            position = list(self.players).index(nonce) + 1
            self.log(f'JOIN cabinet={position} channel={number} peer={writer.get_extra_info("peername")}')
            if len(channels) == 2:
                self.log(f'READY cabinet={position}; waiting for all authorized lobby channels')
                self._notify()
            valid_nbd1 = nbd1_wire_sizes(guid)
            timed_segment_size = GAMES[guid][1] + TIMED_HEADER.size
            while True:
                kind, body, raw = await read_frame(reader)
                if not self.started or channel.peer is None or self.failed:
                    raise ValueError('traffic before authorized lobby start')
                valid = ((kind == b'PIN1' and len(body) == 8) or
                         (kind == b'PON1' and len(body) == 16) or
                         (kind == b'NBD1' and len(raw) in valid_nbd1) or
                         (kind == b'IRP1' and self.indy_race_udp and INDY_PAIR_MIN <= len(raw) <= INDY_PAIR_MAX))
                if not valid:
                    raise ValueError('invalid relay data message')
                deliveries = None
                if self.star_active and channel.number == 0 and (kind == b'PON1' or (kind == b'NBD1' and len(body) == timed_segment_size)):
                    deliveries = self.star_route(channel.cabinet, int.from_bytes(kind, 'little'), memoryview(raw))
                if channel.backlog is not None:
                    try:
                        channel.backlog.put_nowait((time.monotonic(), raw if deliveries is None else deliveries))
                    except asyncio.QueueFull:
                        raise ValueError('fake-latency backlog overflow')
                elif deliveries is not None:
                    for write, packet in deliveries:
                        write(packet)
                else:
                    peer_writer = channel.peer.writer
                    peer_writer.write(raw)
                    if peer_writer.transport.get_write_buffer_size() > WRITE_HIGH_WATER:
                        await asyncio.wait_for(peer_writer.drain(), 30)
        except (asyncio.IncompleteReadError, ConnectionError, asyncio.TimeoutError, ValueError, OSError) as exc:
            self.log(f'CHANNEL CLOSED: {type(exc).__name__}: {exc}')
        finally:
            channels = self.players.get(nonce)
            if channel is not None and channels is not None and channels.get(channel.number) is channel:
                if self.started:
                    self.fail('a cabinet disconnected or sent invalid traffic')
                else:
                    self.players.pop(nonce, None)
                    if not self.players:
                        self.guid = None
                    for c in channels.values():
                        c.writer.close()
                    self.log('Cabinet left waiting room; remaining join order retained.')
                    self._notify()
            writer.close()
            with contextlib.suppress(OSError, asyncio.TimeoutError):
                await asyncio.wait_for(writer.wait_closed(), 2)
            self.tasks.discard(task)
            self.connections.discard(writer)

    async def close(self):
        pumps = list(self.pumps)
        await self.reset()
        tasks = list(self.tasks)
        for w in list(self.connections):
            w.close()
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, *pumps, return_exceptions=True)


async def warmup_jit(force=False):
    """Pre-compile PyPy3 JIT traces for the event-loop + FastChannelProtocol hot path.

    PyPy's meta-tracing JIT compiles loops/functions around ~1039-1619 iterations.
    Without startup warmup, a 3-cabinet race hits that threshold ~15-25s into the
    very first race on a weak CPU, causing a one-off event-loop stall.
    """
    if not force and getattr(sys, 'implementation', None) and sys.implementation.name != 'pypy':
        return
    with contextlib.suppress(Exception):
        loop = asyncio.get_running_loop()
        room = Room(log=lambda *_: None)
        room.started = True
        # Only Model 3 timed games carry this header. INDY 500's slightly
        # larger native payload would make a synthetic timed frame too big.
        guid = max((g for g, (game, _) in GAMES.items() if game in STAR_GAMES),
                   key=lambda g: GAMES[g][1])
        payload = GAMES[guid][1]
        fast2 = payload + HEADER.size
        fast1 = fast2 + TIMED_HEADER.size
        valid = nbd1_wire_sizes(guid)
        pkt = frame(b'NBD1', b'\x5a' * (payload + TIMED_HEADER.size))
        pin = frame(b'PIN1', b'\0' * 8)
        combo = pkt + pin
        iters = 1700
        lanes = 2
        expected = iters * len(combo) * lanes
        received = 0
        sink_done = loop.create_future()

        class _SinkProto(asyncio.Protocol):
            def data_received(self, data):
                nonlocal received
                received += len(data)
                if received >= expected and not sink_done.done():
                    sink_done.set_result(True)

        transports = []
        protos = []
        srcs = []
        for _ in range(lanes):
            s1, s2 = socket.socketpair()
            s3, s4 = socket.socketpair()
            for s in (s1, s2, s3, s4):
                s.setblocking(False)
            t_in, p_in = await loop.connect_accepted_socket(
                lambda: FastChannelProtocol(room, None, None, loop), s2)
            p_in.transport = t_in
            t_peer, _ = await loop.connect_accepted_socket(asyncio.Protocol, s3)
            t_sink, _ = await loop.connect_accepted_socket(_SinkProto, s4)
            t_src, _ = await loop.connect_accepted_socket(asyncio.Protocol, s1)
            p_in.bind_peer(t_peer, fast1, fast2, valid, None)
            transports.extend((t_src, t_in, t_peer, t_sink))
            protos.append(p_in)
            srcs.append(t_src)
        for i in range(iters):
            if i & 7 == 0:
                for ts in srcs:
                    ts.write(combo[:13])
                await asyncio.sleep(0)
                for ts in srcs:
                    ts.write(combo[13:])
            else:
                for ts in srcs:
                    ts.write(combo)
            await asyncio.sleep(0)
        await asyncio.wait_for(sink_done, 5.0)
        for p_in in protos:
            if not p_in.done.done():
                p_in.done.set_result(None)
        for tr in transports:
            tr.close()
        await asyncio.sleep(0)
        gc.collect()


async def serve(args):
    # Lobby master authorization is the only start mechanism. No stdin thread,
    # console commands, legacy room or command-file control surface.
    _enable_winmm_high_res()
    await warmup_jit()
    Hub = online_lobby.Hub
    protocol = Room(log=lambda line: print(line, flush=True),
                    latency_ms=args.latency_ms, jitter_ms=args.jitter_ms,
                    tick_rate=args.tick_rate)
    hub = Hub(protocol, log=lambda line: print(line, flush=True),
              latency_ms=args.latency_ms, jitter_ms=args.jitter_ms,
              tick_rate=args.tick_rate, autostart=args.autostart,
              adaptive_tick=not args.no_adaptive_tick, adaptive_simulate=args.simulate_congestion)
    server = await asyncio.start_server(hub.handle, args.bind, args.port, limit=65536)
    UdpRelay = relay_udp.UdpRelay
    udp = None
    if not getattr(args, 'tcp_only', False):
        udp = UdpRelay(protocol.latency)
        try:
            await asyncio.get_running_loop().create_datagram_endpoint(lambda: udp, local_addr=(args.bind, args.port), family=socket.AF_INET)
        except BaseException:
            server.close()
            await server.wait_closed()
            raise
    protocol.udp = udp
    hub.start()
    print(f'Async game relay listening on {args.bind}:{args.port}; trusted VPN/firewall only', flush=True)
    print('Use Supermodel Online: create/join a lobby; the master presses Start Link.', flush=True)
    if protocol.latency.enabled:
        print(f'Fake latency enabled: {protocol.latency.describe()}; '
              'game traffic only, roughly twice that in round trip.', flush=True)
    if protocol.tick_rate != DEFAULT_TICK_RATE:
        print(f'Tick rate configured: {protocol.tick_rate} Hz '
              f'(~{1000.0 / protocol.tick_rate:.1f} ms update interval).', flush=True)
    if udp is not None:
        print(f'UDP race lane listening on {args.bind}:{args.port} (default); allow BOTH TCP and UDP on this port.', flush=True)
    else:
        print('UDP race lane disabled by --tcp-only: all game traffic uses the TCP ring.', flush=True)
    print('In-race snapshots use UDP only (TCP stays connected but silent); setup, race start, state changes and '
          'fallback use TCP. Sega Rally 2 uses UDP for prediction; INDY 500 keeps ordered TCP control with UDP race motion.', flush=True)
    print('Stop this relay with Ctrl+C.', flush=True)
    try:
        await asyncio.Event().wait()
    finally:
        server.close()
        if udp is not None:
            udp.close()
        # Python 3.13 Server.wait_closed() also waits for client transports.
        # Close active rooms first, otherwise shutdown can wait on itself.
        await hub.close()
        await protocol.close()
        await server.wait_closed()


def parse_window(text):
    lo, _, hi = text.partition('-')
    lo, hi = float(lo), float(hi)
    if not 0 <= lo < hi <= 3600:
        raise argparse.ArgumentTypeError('expected FROM-TO seconds, e.g. 20-40')
    return lo, hi


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bind', default='127.0.0.1', help='listen address (default: loopback); use a VPN address or 0.0.0.0 for remote clients')
    parser.add_argument('--port', type=int, default=1970, help='TCP/UDP relay port (default: 1970)')
    parser.add_argument('--tcp-only', action='store_true', help='carry all game traffic on the TCP ring; by default in-race snapshots use UDP and TCP stays silent during races')
    parser.add_argument('--tick-rate', type=int, default=DEFAULT_TICK_RATE, dest='tick_rate',
                        help=f'game network update rate in Hz sent to connected emulators ({MIN_TICK_RATE}-{MAX_TICK_RATE}, default {DEFAULT_TICK_RATE})')
    parser.add_argument('--latency-ms', type=int, default=0, dest='latency_ms',
                        help='fake one-way latency in ms added to relayed game traffic after Start Link (default 0 = off)')
    parser.add_argument('--jitter-ms', type=int, default=0, dest='jitter_ms',
                        help='random +/- jitter in ms applied to --latency-ms; 0 = constant delay')
    parser.add_argument('--no-adaptive-tick', action='store_true', dest='no_adaptive_tick',
                        help='keep --tick-rate fixed; by default rooms whose clients all support it lower the rate '
                             'under congestion (down to 10 Hz) and restore it when the link is clean')
    parser.add_argument('--simulate-congestion', type=parse_window, default=None, dest='simulate_congestion', metavar='FROM-TO',
                        help='test/CI only: treat every adaptive room as congested between FROM and TO seconds after Start Link')
    parser.add_argument('--autostart', type=int, default=0, dest='autostart', metavar='N',
                        help='test/CI only: launch a lobby automatically once N cabinets have joined '
                             '(0 = normal, master presses Start Link)')
    args = parser.parse_args()
    if not 0 <= args.autostart <= 16:
        parser.error('--autostart must be 0-16')
    if not 1 <= args.port <= 65535:
        parser.error('--port must be 1-65535')
    if not MIN_TICK_RATE <= args.tick_rate <= MAX_TICK_RATE:
        parser.error(f'--tick-rate must be {MIN_TICK_RATE}-{MAX_TICK_RATE}')
    if not 0 <= args.latency_ms <= 5000:
        parser.error('--latency-ms must be 0-5000')
    if not 0 <= args.jitter_ms <= 5000:
        parser.error('--jitter-ms must be 0-5000')
    try:
        asyncio.run(serve(args))
    except KeyboardInterrupt:
        pass


# Namespaces isolate the original UDP and lobby globals (HEADER, Room, GAMES,
# etc.). They are compiled once at import/startup, never per tick or packet.
# Sources are embedded as plain readable text, not downloaded or unpacked.
import types as _types

def _bundled_module(name,source,bindings=None):
    module=_types.ModuleType(name)
    module.__file__=__file__+'['+name+']'
    if bindings:
        module.__dict__.update(bindings)
    exec(compile(source,module.__file__,'exec'),module.__dict__)
    return module

relay_udp=_bundled_module('relay_udp',r'''
#!/usr/bin/env python3
"""Bounded UDP race-snapshot lane. GPL-3.0-or-later.

TCP owns authorization, link setup, race-start control, chat and session
lifetime. During a race each cabinet sends its snapshot by UDP only (latest
wins, never resent) and the TCP ring stays silent except for a keyframe when
race state changes. Snapshots are usually XOR deltas against that keyframe;
the relay forwards opaque bytes and never needs the keyframe itself. Clients fall back to the TCP ring by
themselves whenever any cabinet stops confirming UDP delivery. Bearer
cookies protect against off-path injection, NOT eavesdropping/on-path attackers.
Use the same trusted VPN/firewall as the TCP relay. Standard library / PyPy3.
"""
import asyncio
import secrets
import struct
import time
import socket

HEADER = struct.Struct('<4sBBBB16sIHHQ')
DATAGRAM = 1200
CHUNK = DATAGRAM - HEADER.size
# Largest native segment (dirtdvls 3584) + 40-byte client trailer + 112-byte
# streamed-word mask + 1 encoding byte.
MAX_ENCODED = 3737
WIRE_VERSION = 5
ACK_CLOCK = struct.Struct('<Q')  # relay monotonic microseconds appended to every ACK
HELLO, ACK, SNAPSHOT, HOST_STATUS, ROUTE = 1, 2, 3, 4, 5
CONFIG = struct.Struct('<IIII16s')


def parse(data):
    if not HEADER.size <= len(data) <= DATAGRAM:
        return None
    h = HEADER.unpack_from(data)
    magic, version, kind, part, parts, token, seq, origin, total, stamp = h
    if magic != b'UGP1' or version != WIRE_VERSION:
        return None
    if kind == ACK:
        return h if len(data) == HEADER.size + ACK_CLOCK.size and not (part or parts or total) else None
    if kind == HELLO:
        # Adaptive-room clients report receive-side queueing (total, ms) and loss (part, %).
        return h if len(data) == HEADER.size and not parts else None
    if kind in (HOST_STATUS, ROUTE):
        return h if len(data) == HEADER.size and not (part or parts or total) else None
    if kind != SNAPSHOT or not 2 <= total <= MAX_ENCODED or not 0 < stamp <= 0x7fffffffffffffff:
        return None
    expected_parts = (total + CHUNK - 1) // CHUNK
    if parts != expected_parts or part >= parts or len(data) != HEADER.size + min(CHUNK, total - part * CHUNK):
        return None
    return h


class Session:
    __slots__ = ('room', 'index', 'token', 'ip', 'address', 'last_hello', 'credit', 'credit_at', 'rate', 'max_snapshot', 'last_seq', 'seen', 'stamp', 'total', 'parts', 'mask', 'host_ready', 'status_at', 'status_stamp',
                 'uplink_delay', 'uplink_loss', 'feedback_queue_ms', 'feedback_loss', 'feedback_at')
    def __init__(self, room, index, ip):
        self.room, self.index, self.ip = room, index, ip
        self.token = secrets.token_bytes(16)
        self.address = None
        self.last_hello = 0.0
        indy_pose = getattr(room, 'guid', None) == INDY500_GUID
        indy_wire = INDY500_RACE_WIRE if getattr(room, 'indy_race_udp', False) else INDY500_POSE_WIRE
        rally_pose = getattr(room, 'guid', None) == SRALLYC_GUID
        daytona_pose = getattr(room, 'guid', None) == DAYTONA_GUID
        sgt_pose = getattr(room, 'guid', None) == SGT24H_GUID
        model2_pose = SGT24H_POSE_WIRE if sgt_pose else indy_wire if indy_pose else SRALLYC_POSE_WIRE if rally_pose else DAYTONA_POSE_WIRE if daytona_pose else 0
        self.max_snapshot = model2_pose + 40 + 1 if model2_pose else MAX_ENCODED  # trailer + encoding byte
        self.rate = ((self.max_snapshot + HEADER.size) * 60 if model2_pose else
                     (MAX_ENCODED + 3 * HEADER.size) * room.tick_rate)
        self.credit = self.rate // 4 + self.max_snapshot
        self.credit_at = time.monotonic()
        self.last_seq = self.mask = self.stamp = self.total = self.parts = 0
        self.seen = False
        self.host_ready = self.status_at = 0.0
        self.status_stamp = 0
        # Congestion evidence for adaptive rooms: what this cabinet sends us and,
        # from its hello feedback, what it receives from us.
        self.uplink_delay, self.uplink_loss = DelayMeter(), LossMeter()
        self.feedback_queue_ms = self.feedback_loss = 0
        self.feedback_at = 0.0


class UdpRelay(asyncio.DatagramProtocol):
    def __init__(self, latency=None):
        self.transport = None
        self.sessions = {}
        self.latency = latency
        self.pending = 0
        self.accepted = self.forwarded = self.dropped = 0
        self.bytes_in = self.bytes_out = 0
        self.port = 0

    def connection_made(self, transport):
        self.transport = transport
        self.port = transport.get_extra_info('sockname')[1]

    def register(self, room, channels):
        # Called only after the authorized TCP room roster is fixed.
        sessions = []
        for index, pair in enumerate(channels):
            if not getattr(pair[0], 'hybrid', False):
                sessions.append(None)
                continue
            peer = pair[0].writer.get_extra_info('peername')
            session = Session(room, index, peer[0])
            while session.token in self.sessions:
                session.token = secrets.token_bytes(16)
            self.sessions[session.token] = session
            sessions.append(session)
        room.udp_sessions = sessions
        return sessions

    def config(self, room, sessions, index):
        s = sessions[index]
        base = CONFIG.pack(1, self.port, index, len(sessions), s.token)
        if getattr(room, 'indy_race_udp', False):
            return b'RLUI', base
        port = getattr(room, 'host_udp_port', 0)
        if not port or any(peer is None for peer in sessions):
            return b'RLU1', base
        # Public IP is derived from the authenticated creator TCP connection,
        # never a client-supplied arbitrary forwarding destination.
        host = socket.inet_aton(sessions[0].ip)
        extra = host + struct.pack('<III', port, room.tick_rate, len(sessions) if index == 0 else 0)
        if index == 0:
            extra += b''.join(socket.inet_aton(peer.ip) + peer.token for peer in sessions)
        return b'RLU2', base + extra

    def routes(self, room, now, requestor=None):
        sessions = room.udp_sessions
        # All cabinets must prove recent host reachability, not just the creator.
        # A short, repeatedly renewed route lease makes fallback room-wide.
        active = bool(getattr(room, 'host_udp_port', 0)) and all(
            s is not None and s.address is not None and now - s.last_hello < 2.0
            and s.host_ready and now - s.host_ready < 1.5 for s in sessions)
        changed = active != getattr(room, 'host_udp_active', False)
        if changed:
            room.host_udp_active = active
            room.log('UDP route: ' + ('creator-hosted (all cabinets reachable)' if active else 'central relay fallback'))
        room.host_route_serial = (getattr(room, 'host_route_serial', 0) + 1) & 0xffffffff
        # O(N) heartbeats, not O(N^2) fanout: broadcast only on route changes.
        for dest in (sessions if changed or requestor is None else (requestor,)):
            if dest is not None and dest.address is not None and now - dest.last_hello < 2.0:
                self.transport.sendto(HEADER.pack(b'UGP1', WIRE_VERSION, ROUTE, 0, 0, dest.token,
                    room.host_route_serial, dest.index, 0, int(active)), dest.address)

    def unregister(self, room):
        for s in getattr(room, 'udp_sessions', ()):
            if s is not None:
                self.sessions.pop(s.token, None)
        room.udp_sessions = []

    def _send(self, room, token, packet, address):
        self.pending -= 1
        s = self.sessions.get(token)
        if s is not None and s.room is room and room.started and not room.failed and s.address == address:
            self.transport.sendto(packet, address)
            self.forwarded += 1
            self.bytes_out += len(packet)

    def datagram_received(self, data, address):
        h = parse(data)
        if h is None:
            self.dropped += 1
            return
        _, version, kind, part, parts, token, seq, origin, total, stamp = h
        s = self.sessions.get(token)
        if s is None or s.room.failed or not s.room.started or origin != s.index:
            self.dropped += 1
            return
        now = time.monotonic()
        if kind == HELLO:
            # UDP NAT rebinding is allowed only with the session cookie and the
            # same public IP as the authorized TCP connection. No data fanout
            # until endpoint proof; ACK is no larger than the request.
            if address[0] != s.ip or now - s.last_hello < 0.1:
                self.dropped += 1
                return
            s.address, s.last_hello = address, now
            if s.room.adaptive:
                s.feedback_queue_ms, s.feedback_loss, s.feedback_at = total, part, now
            # The relay clock lets cabinets measure each other's snapshot age.
            self.transport.sendto(HEADER.pack(b'UGP1', WIRE_VERSION, ACK, 0, 0, token, seq, origin, 0, stamp)
                                  + ACK_CLOCK.pack(time.monotonic_ns() // 1000), address)
            return
        if kind == HOST_STATUS:
            if (not getattr(s.room, 'host_udp_port', 0) or address != s.address
                    or now - s.last_hello > 2.0 or seq not in (0, 1) or not 0 < stamp <= 0x7fffffffffffffff
                    or stamp <= s.status_stamp or now - s.status_at < 0.1):
                self.dropped += 1
                return
            s.status_at = now
            s.status_stamp = stamp
            s.host_ready = now if seq else 0.0
            self.routes(s.room, now, s)
            return
        if kind != SNAPSHOT or total > s.max_snapshot or address != s.address or now - s.last_hello > 3.0:
            self.dropped += 1
            return
        s.credit = min(s.rate // 4 + s.max_snapshot, s.credit + max(0.0, now - s.credit_at) * s.rate)
        s.credit_at = now
        if s.credit < len(data):
            self.dropped += 1
            return
        s.credit -= len(data)
        if s.seen and seq != s.last_seq and not 0 < ((seq - s.last_seq) & 0xffffffff) < 0x80000000:
            self.dropped += 1
            return
        if not s.seen or seq != s.last_seq:
            s.last_seq, s.seen, s.mask = seq, True, 0
            s.stamp, s.total, s.parts = stamp, total, parts
        if (stamp, total, parts) != (s.stamp, s.total, s.parts) or s.mask & (1 << part):
            self.dropped += 1
            return
        s.mask |= 1 << part
        if part == 0 and s.room.adaptive:
            s.uplink_delay.note(time.monotonic_ns() // 1000 - stamp)
            s.uplink_loss.note(seq)
        self.accepted += 1
        self.bytes_in += len(data)
        body = data[HEADER.size:]
        loop = None
        for dest in s.room.udp_sessions:
            if dest is None or dest is s or dest.address is None or now - dest.last_hello > 3.0:
                continue
            packet = HEADER.pack(b'UGP1', WIRE_VERSION, SNAPSHOT, part, parts, dest.token, seq, origin, total, stamp) + body
            if self.latency is not None and self.latency.enabled:
                if self.pending >= 4096:
                    self.dropped += 1
                    continue
                if loop is None:
                    loop = asyncio.get_running_loop()
                self.pending += 1
                loop.call_later(self.latency.sample(), self._send, s.room, dest.token, packet, dest.address)
            else:
                self.transport.sendto(packet, dest.address)
                self.forwarded += 1
                self.bytes_out += len(packet)

    def error_received(self, exc):
        # ICMP for a lost/unreachable endpoint must not fail unrelated rooms.
        self.dropped += 1

    def close(self):
        self.sessions.clear()
        if self.transport is not None:
            self.transport.close()

''',{name:globals()[name] for name in ('DelayMeter','LossMeter','INDY500_GUID','INDY500_POSE_WIRE','INDY500_RACE_WIRE','SRALLYC_GUID','SRALLYC_POSE_WIRE','DAYTONA_GUID','DAYTONA_POSE_WIRE','SGT24H_GUID','SGT24H_POSE_WIRE')})

online_lobby=_bundled_module('online_lobby',r'''
#!/usr/bin/env python3
"""GUI lobby control on the existing relay TCP port. GPL-3.0-or-later.

This is a module used by relay.py, not a second server to start.
Trusted VPN only: capability tickets prevent accidental/cross-room registration,
not eavesdropping or access by untrusted users. No ROMs are transferred.
"""
import asyncio
import contextlib
import secrets
import struct
import time
import socket

# Stable GUI IDs, NOT alphabetic order or packet GUID arithmetic.
INDY500_GAME = 9
INDY500_BIT = 1 << INDY500_GAME
SRALLYC_GAME = 10
SRALLYC_BIT = 1 << SRALLYC_GAME
SGT24H_GAME = 12
SGT24H_BIT = 1 << SGT24H_GAME
SGT24H_HELLO = b'Supermodel Online SGT24H1'
SGT24H_RELAY_HELLO = b'Supermodel Online lobby v1 SGT24H1'
DAYTONA_GAME = 11
DAYTONA_BIT = 1 << DAYTONA_GAME
DAYTONA_HELLO = b'Supermodel Online DAYTONA1 '
DAYTONA_RELAY_HELLO = b'Supermodel Online lobby v1 DAYTONA1 '
MODEL2_VIDEO_HELLO = b'Supermodel Online M2VIDEO1 '
MODEL2_VIDEO_RELAY_HELLO = b'Supermodel Online lobby v1 M2VIDEO1 '
DAYTONA_SETTINGS_BITS = 2 | 28 | 224 | 256 | 512 | 4096  # +NoCollisions +RealPlayers +NoPitstop
DAYTONA_DEFAULT_OPTIONS = 2 | (1 << 2)  # Normal / Normal
MODEL2_GAMES = frozenset((INDY500_GAME, SRALLYC_GAME, DAYTONA_GAME, SGT24H_GAME))
SRALLYC_HELLO = b'Supermodel Online (srallyc)'
SRALLYC_RELAY_HELLO = b'Supermodel Online lobby v1 (srallyc)'
BOTH_MODEL2_HELLO = b'Supermodel Online (indy500 room options, srallyc)'
BOTH_MODEL2_RELAY_HELLO = b'Supermodel Online lobby v1 (indy500 room options, srallyc)'
SRALLYC_SETTINGS_BITS = 2 | 28 | 224
SRALLYC_DEFAULT_OPTIONS = 2 | (1 << 2)  # Normal / Normal
MODEL3_MASK = INDY500_BIT - 1
INDY500_HELLO = b'Supermodel Online (indy500)'
RELAY_HELLO = b'Supermodel Online lobby v1 (indy500)'
INDY500_ROOM_HELLO = b'Supermodel Online (indy500 room options)'
INDY500_ROOM_RELAY_HELLO = b'Supermodel Online lobby v1 (indy500 room options)'
INDY500_SETTINGS_BITS = 2 | 28 | 224 | 512 | (1 << 11)
INDY500_DEFAULT_OPTIONS = 2 | (2 << 2) | (1 << 11)  # Normal, Normal, Handicap On
GAMES = [("daytona2", 0x5bf177da34878), ("dayto2pe", 0x5bf177da34875),
         ("scud", 0x5bf177da34876), ("scudplus", 0x5bf177da34877),
         ("srally2", 0x5bf177da34879), ("lemans24", 0x5bf177da3487a), ("srally2_8p", 0x5bf177da3487b),
         ("dirtdvls", 0x5bf177da3487c), ("scudplus_16", 0x5bf177da3487d), ("indy500", INDY500_GUID), ("srallyc", SRALLYC_GUID), ("daytona", DAYTONA_GUID), ("sgt24h", SGT24H_GUID)]
GAME_MAX_PLAYERS = {"daytona2": 16, "dayto2pe": 16, "srally2": 4, "srally2_8p": 8, "lemans24": 6, "dirtdvls": 4, "scudplus_16": 16, "indy500": INDY500_MAX_CABINETS, "srallyc": SRALLYC_MAX_CABINETS, "daytona": DAYTONA_MAX_CABINETS, "sgt24h": SGT24H_MAX_CABINETS}


def max_players_for_game(game):
    return GAME_MAX_PLAYERS.get(GAMES[game][0], 8)
HELLO = struct.Struct('<III32s')  # version, locally available ROM mask, explicit AsyncNet opt-in, name
CREATE = struct.Struct('<I64s')
CREATE2 = struct.Struct('<I64sII')  # game, title, UDP mode (0=central, 1=creator), UDP port
ROOM = struct.Struct('<IIIII64s')  # id, game, state, count, creator id, title
MEMBER = struct.Struct('<I32s')
LAUNCH = struct.Struct('<IIII16s')  # room, game, reserved index, count, one-session ticket
JOIN2 = struct.Struct('<II16sQ16s')
CHAT_SEND = struct.Struct('<160s')
POLL2 = struct.Struct('<QI')  # OLQ2: client stamp (echoed in OLP2), client's last measured RTT to this host in ms (0 = unknown)
PING_ROW = struct.Struct('<II')  # ORP1 rows: member id, RTT ms to the room host (0 = unknown)
MAX_PING_MS = 9999
CHAT_MSG = struct.Struct('<III32s160s')  # seq, scope (0=lounge, >0=room.id), car (0..16), sender, text
CHAT_JOIN = struct.Struct('<I16s32s')  # version, one-session ticket, fallback name
CHAT_WELCOME = struct.Struct('<III32s64s')  # room, car (1..16), count, assigned name, room title
MAX_LOUNGE_CHAT = 32
MAX_ROOM_CHAT = 64


def text(raw, fallback):
    value = raw.split(b'\0', 1)[0].decode('ascii', 'replace')
    return ''.join(c for c in value if 32 <= ord(c) < 127).strip() or fallback


def fixed(value, size):
    return value.encode('ascii', 'replace')[:size-1].ljust(size, b'\0')


def chat_text(raw, fallback=''):
    decoded = raw.split(b'\0', 1)[0].decode('utf-8', 'replace')
    cleaned = ''.join(' ' if c in '\t\r\n' else c for c in decoded if ord(c) >= 32 and ord(c) != 127).strip()
    return cleaned or fallback


def chat_fixed(value, size):
    encoded = value.encode('utf-8', 'replace')
    if len(encoded) >= size:
        encoded = encoded[:size - 1]
        while encoded and (encoded[-1] & 0xC0) == 0x80:
            encoded = encoded[:-1]
        if encoded and encoded[-1] >= 0xC0:
            encoded = encoded[:-1]
        encoded = encoded.decode('utf-8', 'ignore').encode('utf-8')
    return encoded[:size - 1].ljust(size, b'\0')


def base_game(game):
    # Lobby indices 6 (Sega Rally 2 - 8 Player) and 8 (Scud Race Plus - 16 Player) share the native settings of 4 and 3.
    return 4 if game == 6 else 3 if game == 8 else game


def native_car_limit(game):
    return 16 if game < 2 or game == 8 else 8 if game < 4 or game == DAYTONA_GAME else 0


def valid_room_options(game, value):
    if game == SGT24H_GAME:
        return value == 0  # Native defaults only until operator fields are verified.
    if game in MODEL2_GAMES:
        value &= ~VIDEO60_OPTION  # Independent of the native operator settings.
    if game == INDY500_GAME:
        return value == 0 or bool(value & 2 and not value & ~INDY500_SETTINGS_BITS
                                  and ((value >> 2) & 7) < 5 and ((value >> 5) & 7) < 2)
    if game == SRALLYC_GAME:
        return bool(value & 2 and not value & ~SRALLYC_SETTINGS_BITS
                    and ((value >> 2) & 7) < 4 and ((value >> 5) & 7) < 3)
    if game == DAYTONA_GAME:
        return bool(value & 2 and not value & ~DAYTONA_SETTINGS_BITS
                    and ((value >> 2) & 7) < 4 and ((value >> 5) & 7) < 3)
    if not 0 <= game < INDY500_GAME or value & ~2047 or (value & 1 and base_game(game) not in (0, 3)):
        return False
    base = base_game(game)
    if value & 768 and base >= 4:
        return False
    if not value & 2:
        return not value & ~(769 | VIDEO60_OPTION)
    game = base
    return game < 5 and ((value >> 2) & 7) < (5 if game == 4 else 4) and ((value >> 5) & 7) < (7 if game < 2 else 3 if game < 4 else 2)


def supports_room_video(game, client):
    # Old Model 2 clients can advertise the Model 3 video bit too. They
    # cannot follow a Model 2 rate override without the new HEL1 handshake.
    return client.get('model2_video_capable' if game in MODEL2_GAMES else 'video_capable', False)


def room_capability(game, normal):
    if game == SGT24H_GAME:
        return 'sgt24h_capable'
    if game == INDY500_GAME:
        return 'indy_room_capable'
    if game == SRALLYC_GAME:
        return 'srallyc_capable'
    if game == DAYTONA_GAME:
        return 'daytona_capable'
    return normal


def all_native(room):
    capability = room_capability(room.game, 'native_capable')
    return all(m.get(capability) for m in room.members)


def first_free_car(room):
    used = {m.get('native_car', 0) for m in room.members}
    return next((car for car in range(1, native_car_limit(room.game) + 1) if car not in used), 0)


class Lobby:
    def __init__(self, ident, game, title, owner, log, latency_ms=0, jitter_ms=0, tick_rate=DEFAULT_TICK_RATE, on_change=None, can_gc=None):
        self.id, self.game, self.title = ident, game, title
        self.members = [owner]
        self.state = 0  # waiting / launching / linked / failed
        self.options = (2 | (4 if base_game(game) < 4 else 0)) if (game < 5 or game in (6, 8)) and owner.get('native_capable') else 0
        if game == SRALLYC_GAME:
            self.options = SRALLYC_DEFAULT_OPTIONS
        if game == DAYTONA_GAME:
            self.options = DAYTONA_DEFAULT_OPTIONS
        # An untouched Indy room can still admit an old client. Stock rules
        # are selected automatically only while the entire roster supports them.
        self.indy_automatic_defaults = game == INDY500_GAME
        owner['native_car'] = 1 if native_car_limit(game) else 0
        self.frozen_native_cars = {}
        self.host_mode = self.host_port = 0
        self.host_checking = False
        self.host_deadline = self.host_last = 0.0
        self.host_probe = b''
        self.host_task = None
        self.host_launch_pending = False
        self.directory_ready = False
        self.listed_count = 1
        self.deadline = 0
        self.tickets = {}
        self.ticket_meta = {}  # ticket -> (car_number_1based, player_name)
        self.chat = []  # (seq, car, sender, message)
        self.next_chat_seq = 1
        self.rank_updates = {}  # ticket -> (rank, monotonic timestamp, writer)
        self.chat_clients = {}  # writer -> client dict
        self.returning = False  # Return-everyone window: suppress disconnect chat
        # Fake latency and tick rate are relay-wide settings; every lobby's data link inherits them.
        self.board = Room(log=lambda line: log(f'LOBBY {ident}: {line}'),
                          latency_ms=latency_ms, jitter_ms=jitter_ms, tick_rate=tick_rate,
                          on_change=on_change, can_gc=can_gc)

    def effective_options(self):
        if self.indy_automatic_defaults:
            return INDY500_DEFAULT_OPTIONS if all_native(self) else 0
        return self.options


class Hub:
    def __init__(self, legacy, log=print, launch_timeout=90, latency_ms=0, jitter_ms=0, tick_rate=DEFAULT_TICK_RATE, autostart=0, adaptive_tick=True, adaptive_simulate=None):
        self.legacy, self.log, self.launch_timeout = legacy, log, launch_timeout
        self.autostart = autostart  # 0 = manual Start Link (normal operation)
        self.latency_ms, self.jitter_ms = latency_ms, jitter_ms
        self.tick_rate = tick_rate
        self.adaptive_tick = adaptive_tick  # rooms whose members all support it adapt below tick_rate
        self.adaptive_simulate = adaptive_simulate
        self.clients, self.rooms, self.tickets = {}, {}, {}
        self.next_client = self.next_room = 1
        self.lounge_chat = []  # (seq, 0, sender, message)
        self.next_lounge_seq = 1
        self.connections, self.tasks = set(), set()
        self.monitor_task = None
        self._wakeup = None

    def start(self):
        self._wakeup = asyncio.Event()
        self.monitor_task = asyncio.create_task(self.monitor())

    def notify(self):
        if self._wakeup is not None:
            self._wakeup.set()

    def _can_gc(self):
        return not any(r.state == 2 for r in self.rooms.values())

    def send(self, client, kind, payload=b''):
        w = client['writer']
        if w.is_closing():
            return
        if w.transport.get_write_buffer_size() > 65536:
            w.close()  # a slow GUI must not accumulate unbounded snapshots
            return
        w.write(frame(kind, payload))

    def send_chat(self, client, seq, scope, car, sender, message):
        self.send(client, b'OLM1', CHAT_MSG.pack(seq, scope, car, chat_fixed(sender, 32), chat_fixed(message, 160)))

    def replay_lounge_chat(self, client):
        for seq, car, sender, message in self.lounge_chat:
            self.send_chat(client, seq, 0, car, sender, message)

    def replay_room_chat(self, client, room):
        for seq, car, sender, message in room.chat:
            self.send_chat(client, seq, room.id, car, sender, message)

    def post_lounge_chat(self, sender, message):
        if not message:
            return
        seq = self.next_lounge_seq
        self.next_lounge_seq += 1
        self.lounge_chat.append((seq, 0, sender, message))
        if len(self.lounge_chat) > MAX_LOUNGE_CHAT:
            del self.lounge_chat[:-MAX_LOUNGE_CHAT]
        for peer in tuple(self.clients.values()):
            if peer['room'] == 0:
                self.send_chat(peer, seq, 0, 0, sender, message)

    def post_room_chat(self, room, car, sender, message):
        if not message:
            return
        seq = room.next_chat_seq
        room.next_chat_seq += 1
        room.chat.append((seq, car, sender, message))
        if len(room.chat) > MAX_ROOM_CHAT:
            del room.chat[:-MAX_ROOM_CHAT]
        for member in tuple(room.members):
            if member['id'] in self.clients and member['room'] == room.id:
                self.send_chat(member, seq, room.id, car, sender, message)
        for cc in tuple(room.chat_clients.values()):
            self.send_chat(cc, seq, room.id, car, sender, message)

    def error(self, c, message):
        self.send(c, b'OLE1', fixed(message, 160))

    def snapshot(self, c):
        rooms = [r for r in self.rooms.values()
                 if (r.host_mode != 3 or c.get('room_host_capable'))
                 and (r.game not in MODEL2_GAMES or c['mask'] & (1 << r.game))]
        self.send(c, b'OLB1', struct.pack('<III', len(rooms), c['id'], c['room']))
        for room in rooms:
            # Discovery metadata only, not the hosted room's membership/names.
            members = room.members
            if room.host_mode == 3 and room.directory_ready:
                members = [dict(id=room.members[0]['id'] + i, name='Creator' if i == 0 else 'Player') for i in range(room.listed_count)]
            body = ROOM.pack(room.id, room.game, room.state, len(members), room.members[0]['id'], fixed(room.title, 64))
            body += b''.join(MEMBER.pack(m['id'], fixed(m['name'], 32)) for m in members)
            self.send(c, b'OLR1', body)
            if c.get('full_host_capable'):
                port = room.host_port if room.host_mode in (2, 3) else getattr(room.board, 'host_udp_port', 0)
                mode = room.host_mode or (1 if port else 0)
                self.send(c, b'OLU2', struct.pack('<IIII', room.id, port, mode, int(room.host_checking)))
            elif c.get('host_capable'):
                self.send(c, b'OLU1', struct.pack('<III', room.id, getattr(room.board, 'host_udp_port', 0), 1 if getattr(room.board, 'host_udp_port', 0) else 0))
            if c.get(room_capability(room.game, 'options_capable')):
                # Pre-Video60 clients never see bit 1024 (they cannot join such a room anyway).
                options = room.effective_options()
                shown = options if supports_room_video(room.game, c) else options & ~VIDEO60_OPTION
                if room.game == INDY500_GAME and not c.get('indy_nocpu_capable'):
                    shown &= ~512  # older Indy clients reject unknown options even while browsing
                self.send(c, b'ORO1', struct.pack('<II', room.id, shown))
            if c.get('ping_capable'):
                # Each member's RTT to this host (what it reported in its last OLQ2); 0 = not measured yet.
                body = struct.pack('<II', room.id, len(members))
                body += b''.join(PING_ROW.pack(m['id'], m.get('ping_ms', 0) if room.state == 0 or m['id'] in self.clients else 0) for m in members)
                self.send(c, b'ORP1', body)
            # Version check: relay reports repo hash + client version + status.
            if c.get('ping_capable'):
                sv = c.get('supermodel_version', '')
                sh = c.get('supermodel_hash', '')
                if REPO_HASH and sh:
                    vstatus = 'up_to_date' if REPO_HASH == sh else 'update_available'
                else:
                    vstatus = 'unknown'
                relay_ver = REPO_VERSION or 'unknown'
                body = struct.pack('<II', room.id, 1)
                body += struct.pack('<64s64s8s', fixed(relay_ver, 64), fixed(sv, 64), vstatus.encode())
                self.send(c, b'ORV1', body)
            if c.get(room_capability(room.game, 'native_capable')) and not (room.host_mode == 3 and room.directory_ready):
                enabled = all_native(room)
                body = struct.pack('<III', room.id, int(enabled), len(members))
                body += b''.join(struct.pack('<II', m['id'], (room.frozen_native_cars.get(m['id'], 0) if room.state else m.get('native_car', 0)) if enabled else 0) for m in members)
                self.send(c, b'ORN1', body)
        self.send(c, b'OLZ1')

    def broadcast(self):
        for c in tuple(self.clients.values()):
            self.snapshot(c)

    async def destroy(self, room, reason):
        if self.rooms.pop(room.id, None) is None:
            return
        normal_end = getattr(room, 'normal_end', False)
        if room.host_mode == 3 and room.directory_ready:
            # Expiring/removing a directory listing never stops a native room.
            await room.board.close()
            self.broadcast()
            return
        if room.host_task is not None and room.host_task is not asyncio.current_task():
            room.host_task.cancel()
            await asyncio.gather(room.host_task, return_exceptions=True)
        self.send(room.members[0], b'OHS1', struct.pack('<I', room.id)) if room.members[0].get('full_host_capable') else None
        for ticket in room.tickets.values():
            self.tickets.pop(ticket, None)
        for cc in tuple(room.chat_clients.values()):
            with contextlib.suppress(OSError, RuntimeError):
                if not cc['writer'].is_closing():
                    cc['writer'].write(frame(b'RLE1', struct.pack('<II', 5, 1 if normal_end else 0)))
            cc['writer'].close()
        room.chat_clients.clear()
        for member in room.members:
            member['room'] = 0
            self.error(member, reason)
        await room.board.close()
        self.broadcast()

    async def leave(self, c, dropped=False):
        room = self.rooms.get(c['room'])
        if room is None:
            c['room'] = 0
            return
        if room.state != 0:
            # The GUI deliberately closes after receiving its launch ticket.
            # Board channels, not the launcher socket, own the running session.
            return
        if room.members[0] is c:
            await self.destroy(room, 'The master left. Create or join another lobby.')
        else:
            room.members.remove(c)
            c['room'] = 0
            if dropped:
                self.post_room_chat(room, 0, 'System', f"{c['name']} disconnected")
            self.broadcast()

    def send_launch(self, member, room, index, endpoint=None):
        payload = LAUNCH.pack(room.id, room.game, index, len(room.members), room.tickets[member['id']])
        kind = b'OLG1'
        if endpoint is not None:
            payload += socket.inet_aton(endpoint[0]) + struct.pack('<I', endpoint[1])
            kind = b'OLG2'
        if member.get(room_capability(room.game, 'options_capable')):
            payload += struct.pack('<I', room.options)
            kind = b'OLG4' if endpoint is not None else b'OLG3'
        if member.get(room_capability(room.game, 'native_capable')):
            payload += struct.pack('<I', room.frozen_native_cars.get(member['id'], 0))
            kind = b'OLG6' if endpoint is not None else b'OLG5'
        self.send(member, kind, payload)

    def authorize(self, room, reason):
        """Reserve cabinet order and hand every member its one-session ticket."""
        if room.host_mode == 3 or room.host_checking or room.state != 0 or not 1 <= len(room.members) <= max_players_for_game(room.game):
            return False
        if room.game in MODEL2_GAMES and room.options & VIDEO60_OPTION and not all(supports_room_video(room.game, m) for m in room.members):
            self.error(room.members[0], 'Update all room members before starting a 60 Hz Model 2 room.')
            return False
        if room.game == INDY500_GAME and room.options & 512 and not all(m.get('indy_nocpu_capable') for m in room.members):
            self.error(room.members[0], 'Update every cabinet before starting an INDY 500 real-players-only room.')
            return False
        if room.game == INDY500_GAME and room.options and not all_native(room):
            self.error(room.members[0], 'Update all cabinet clients before starting with INDY 500 room settings.')
            return False
        if room.game == SGT24H_GAME and (not all_native(room) or not valid_room_options(room.game, room.options)):
            self.error(room.members[0], 'Super GT 24h requires compatible clients and native default settings.')
            return False
        if room.game == DAYTONA_GAME and (not all_native(room) or not valid_room_options(room.game, room.options)):
            self.error(room.members[0], 'Daytona USA requires Rev A Online support on every cabinet.')
            return False
        if room.game == SRALLYC_GAME and (not all_native(room) or not valid_room_options(room.game, room.options)):
            self.error(room.members[0], 'Sega Rally Championship requires current clients and shared room settings.')
            return False
        if all_native(room) and native_car_limit(room.game) and any(not m.get('native_car') for m in room.members):
            self.error(room.members[0], 'Every player must select a unique CAR NUMBER before Start Link.')
            return False
        room.frozen_native_cars = {m['id']: m.get('native_car', 0) if all_native(room) else 0 for m in room.members}
        room.returning = False
        room.options, room.indy_automatic_defaults = room.effective_options(), False
        room.state = 1
        room.deadline = time.monotonic() + self.launch_timeout
        room.board.guid = GAMES[room.game][1]
        room.board.star = room.game not in MODEL2_GAMES and all(m.get('star_capable') for m in room.members)
        room.board.adaptive = room.game not in MODEL2_GAMES and self.adaptive_tick and all(m.get('adaptive_capable') for m in room.members)
        room.board.adaptive_simulate = self.adaptive_simulate
        # Reserve native cabinet order BEFORE any emulator sockets arrive.
        # Fast slaves cannot become MASTER by completing their ROM load first.
        for index, member in enumerate(room.members):
            ticket = secrets.token_bytes(16)
            while ticket in self.tickets or ticket == bytes(16):
                ticket = secrets.token_bytes(16)
            room.tickets[member['id']] = ticket
            room.ticket_meta[ticket] = (index + 1, member['name'])
            room.board.players[ticket] = {}
            self.tickets[ticket] = room
            if room.host_mode != 2:
                self.send_launch(member, room, index)
        if room.host_mode == 2:
            room.host_launch_pending = True
            body = struct.pack('<IIII', room.id, room.game, self.tick_rate, len(room.members))
            body += b''.join(room.tickets[m['id']] + secrets.token_bytes(16) for m in room.members)
            self.send(room.members[0], b'OHR1', body)
        self.log(f'LOBBY {room.id}: {reason} for {len(room.members)} cabinets ({GAMES[room.game][0]})')
        self.broadcast()
        self.notify()
        return True

    async def host_fallback(self, room, reason):
        if self.rooms.get(room.id) is not room or room.state != 0 or room.host_mode not in (2, 3):
            return
        room.host_mode = room.host_port = 0
        room.host_checking = False
        room.board.udp = self.legacy.udp
        self.send(room.members[0], b'OHS1', struct.pack('<I', room.id))
        self.post_room_chat(room, 0, 'System', 'Self-host failed (' + reason + '). Switched back to relay hosting.')
        self.broadcast()
        self.notify()

    async def test_host(self, room):
        token = room.host_probe
        packet = frame(b'PHQ1', token)
        target = (room.members[0]['ip'], room.host_port)
        class Probe(asyncio.DatagramProtocol):
            def __init__(self): self.ok = False
            def datagram_received(self, data, address):
                if address == target and data == frame(b'PHA1', token): self.ok = True
        probe = Probe()
        transport = None
        try:
            transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(lambda: probe, local_addr=('0.0.0.0', 0), family=socket.AF_INET)
            while self.rooms.get(room.id) is room and room.host_checking and time.monotonic() < room.host_deadline:
                probe.ok = False
                transport.sendto(packet, target)
                tcp_ok = False
                writer = None
                try:
                    reader, writer = await asyncio.wait_for(asyncio.open_connection(*target), 1.0)
                    tune_socket(writer)
                    writer.write(packet)
                    kind, body, _ = await asyncio.wait_for(read_frame(reader), 1.0)
                    tcp_ok = kind == b'PHA1' and body == token
                except (OSError, ValueError, asyncio.TimeoutError, asyncio.IncompleteReadError):
                    pass
                finally:
                    if writer is not None: writer.close()
                if not probe.ok: await asyncio.sleep(.25)
                if tcp_ok and probe.ok:
                    room.host_checking = False
                    if room.host_mode == 3:
                        room.directory_ready = True
                        room.host_last = time.monotonic()
                        self.handoff(room.members[0], room, owner=True)
                        room.members[0]['room'] = 0
                    else:
                        self.post_room_chat(room, 0, 'System', 'Self-host ready: TCP and UDP reachable. Gameplay will use the creator; room/chat stay central.')
                    self.broadcast()
                    self.notify()
                    if self.autostart and len(room.members) >= min(self.autostart, max_players_for_game(room.game)):
                        self.authorize(room, 'self-host verified; autostart')
                    return
                await asyncio.sleep(.25)
            await self.host_fallback(room, 'TCP/UDP reachability test timed out')
        except (OSError, ValueError):
            await self.host_fallback(room, 'reachability test unavailable')
        finally:
            if transport is not None: transport.close()

    def handoff(self, client, room, owner=False):
        ip = '127.0.0.1' if owner else room.members[0]['ip']
        body = struct.pack('<IIII', room.id, room.game, self.tick_rate, room.host_port)
        body += socket.inet_aton(ip) + fixed(room.title, 64) + (room.host_probe if owner else bytes(16))
        self.send(client, b'OHD1', body)

    def directory_advertisement(self, writer, body):
        if len(body) != 28: raise ValueError('directory advertisement size')
        ident, secret, state, count = struct.unpack('<I16sII', body)
        room = self.rooms.get(ident)
        if room is None or room.host_mode != 3 or not room.directory_ready or not secrets.compare_digest(secret, room.host_probe) or writer.get_extra_info('peername')[0] != room.members[0]['ip']:
            raise ValueError('unauthorized directory advertisement')
        if state > 3 or not 1 <= count <= max_players_for_game(room.game): raise ValueError('directory bounds')
        changed = room.state != state or room.listed_count != count
        room.state, room.listed_count, room.host_last = state, count, time.monotonic()
        writer.write(frame(b'ODK1'))
        if changed: self.broadcast()
        self.notify()

    def host_failed(self, room, reason):
        if room.state not in (1, 2): return
        room.state, room.deadline = 3, time.monotonic() + 15
        self.post_room_chat(room, 0, 'System', reason + ' Recreate the room; live host migration is not supported.')
        for cc in tuple(room.chat_clients.values()):
            self.send(cc, b'RLE1', struct.pack('<II', 5, 0))
        self.broadcast()
        self.notify()

    async def command(self, c, kind, body):
        if kind == b'ORO1' and len(body) == 8:
            ident, value = struct.unpack('<II', body)
            room = self.rooms.get(ident)
            indy = room is not None and room.game == INDY500_GAME
            if (room is None or c['room'] != ident or room.members[0] is not c or room.state != 0
                    or room.host_checking or not c.get(room_capability(room.game, 'options_capable'))
                    or not valid_room_options(room.game, value)
                    or (value & 2 and not all_native(room))):
                self.error(c, 'Only the master can change valid room options before launch; update all clients for native settings.')
                return
            if value and not all(m.get('options_capable') for m in room.members):
                self.error(c, 'Update all room members before enabling room options.')
                return
            if indy and value & 512 and not all(m.get('indy_nocpu_capable') for m in room.members):
                self.error(c, 'Update all room members before enabling INDY 500 real players only.')
                return
            if room.game == 0 and value & 1 and not all(m.get('hornet_capable') for m in room.members):
                self.error(c, 'Update all room members before enabling Hornet.')
                return
            if base_game(room.game) < 4 and value & 512 and not all(m.get('race_capable') for m in room.members):
                self.error(c, 'Update all room members before enabling Real players only.')
                return
            if base_game(room.game) < 4 and value & 256 and not all(m.get('race_capable') for m in room.members):
                self.error(c, 'Update all room members before disabling collisions.')
                return
            if value & VIDEO60_OPTION and not all(supports_room_video(room.game, m) for m in room.members):
                self.error(c, 'Update all room members before selecting 60 Hz video.')
                return
            room.indy_automatic_defaults = indy and value == INDY500_DEFAULT_OPTIONS
            room.options = 0 if room.indy_automatic_defaults else value
            self.broadcast()
            return
        if kind == b'OCN1' and len(body) == 8:
            ident, car = struct.unpack('<II', body)
            room = self.rooms.get(ident)
            if (room is None or c['room'] != ident or c not in room.members or room.state or room.host_checking
                    or not c.get('native_capable') or not all_native(room) or not native_car_limit(room.game)
                    or car > native_car_limit(room.game)):
                self.error(c, 'CAR NUMBER can only be selected before launch with updated clients.')
                return
            if car and any(m is not c and m.get('native_car') == car for m in room.members):
                self.error(c, 'That CAR NUMBER is already selected by another player.')
                return
            c['native_car'] = car
            self.broadcast()
            return
        if kind in (b'OHB1', b'OHA1') and len(body) == 8:
            ident, ok = struct.unpack('<II', body)
            room = self.rooms.get(ident)
            if room is None or room.members[0] is not c or c['room'] != ident or ok not in (0, 1):
                raise ValueError('unauthorized host response')
            if room.host_mode not in (2, 3): return  # late reply after a creation-time fallback
            if kind == b'OHB1':
                if room.state != 0 or not room.host_checking or room.host_task is not None: raise ValueError('unexpected host bind response')
                if not ok: await self.host_fallback(room, 'host could not bind TCP/UDP port')
                else: room.host_task = asyncio.create_task(self.test_host(room))
            else:
                if room.state != 1 or not room.host_launch_pending: raise ValueError('unexpected host roster response')
                if not ok:
                    room.host_mode = room.host_port = 0
                    room.host_launch_pending = False
                    room.board.udp = self.legacy.udp
                    self.send(c, b'OHS1', struct.pack('<I', room.id))
                    self.post_room_chat(room, 0, 'System', 'Self-host failed during launch preparation. Switched back to relay hosting.')
                    for index, member in enumerate(room.members):
                        self.send_launch(member, room, index)
                    self.broadcast()
                    self.notify()
                    return
                room.host_launch_pending = False
                for index, member in enumerate(room.members):
                    host = '127.0.0.1' if index == 0 else room.members[0]['ip']
                    self.send_launch(member, room, index, (host, room.host_port))
            self.notify()
            return
        if kind == b'OLQ1' and not body:
            self.snapshot(c)
            return
        if kind == b'OLV1' and len(body) == 68:
            c['supermodel_version'] = text(body, '')
            sv = c['supermodel_version']
            c['supermodel_hash'] = sv.rsplit('-git-', 1)[-1] if '-git-' in sv else ''
            return
        if kind == b'OLQ2' and len(body) == POLL2.size and c.get('ping_capable'):
            stamp, rtt = POLL2.unpack(body)
            c['ping_ms'] = min(rtt, MAX_PING_MS)
            self.send(c, b'OLP2', struct.pack('<Q', stamp))  # echoed first so the client's RTT excludes the snapshot
            self.snapshot(c)
            return
        if kind == b'OLL1' and not body:
            await self.leave(c)
            self.snapshot(c)
            self.replay_lounge_chat(c)
            return
        if kind == b'OLS1' and len(body) == CHAT_SEND.size:
            message = chat_text(body)
            if not message:
                return
            if not c['room']:
                self.post_lounge_chat(c['name'], message)
            else:
                room = self.rooms.get(c['room'])
                if room is not None:
                    car = room.members.index(c) + 1 if c in room.members else 0
                    self.post_room_chat(room, car, c['name'], message)
            return
        if kind in (b'OLC1', b'OLC2', b'OLC3', b'OLC4', b'OLJ1'):
            if c['room']:
                self.error(c, 'Leave your current lobby first.')
                return
            if not c['async']:
                self.error(c, 'AsyncNet must be explicitly enabled before joining.')
                return
            if (kind == b'OLC1' and len(body) == CREATE.size) or (kind in (b'OLC2', b'OLC3', b'OLC4') and len(body) == CREATE2.size):
                mode, host_port = 0, 0
                if kind in (b'OLC2', b'OLC3', b'OLC4'):
                    game, title, mode, host_port = CREATE2.unpack(body)
                    if not c.get('host_capable') or mode not in ((0, 3) if kind == b'OLC4' else (0, 2) if kind == b'OLC3' else (0, 1)) or (kind == b'OLC3' and not c.get('full_host_capable')) or (kind == b'OLC4' and not c.get('room_host_capable')) or (mode and not 1024 <= host_port <= 65535) or (mode == 0 and host_port):
                        raise ValueError('invalid UDP hosting selection')
                    if mode == 1 and self.legacy.udp is None:
                        self.error(c, 'Self-hosted UDP is unavailable while the relay uses --tcp-only.')
                        return
                else:
                    game, title = CREATE.unpack(body)
                if game >= len(GAMES) or not c['mask'] & (1 << game):
                    self.error(c, 'This exact ROM (and required parent) is not available locally.')
                    return
                if game == INDY500_GAME and mode in (1, 2):
                    self.error(c, 'INDY 500 supports full creator-hosted TCP rooms only (mode 3). Choose Central relay or full self-host.')
                    return
                if game == SGT24H_GAME and mode in (1, 2):
                    self.error(c, 'Super GT 24h supports Central relay or full creator-hosted rooms only (mode 3).')
                    return
                if game == DAYTONA_GAME and mode in (1, 2):
                    self.error(c, 'Daytona USA supports Central relay or full creator-hosted rooms only (mode 3).')
                    return
                if game == SRALLYC_GAME and mode in (1, 2):
                    self.error(c, 'Sega Rally Championship supports Central relay or full creator-hosted rooms only (mode 3).')
                    return
                if len(self.rooms) >= 16:
                    self.error(c, 'Relay lobby limit reached (16).')
                    return
                room = Lobby(self.next_room, game, text(title, c['name'] + "'s lobby"), c, self.log,
                             latency_ms=self.latency_ms, jitter_ms=self.jitter_ms, tick_rate=self.tick_rate,
                             on_change=self.notify, can_gc=self._can_gc)
                room.board.udp = self.legacy.udp
                room.board.host_udp_port = host_port if mode == 1 else 0
                if mode in (2, 3):
                    room.host_mode, room.host_port, room.host_checking = mode, host_port, True
                    room.host_probe = secrets.token_bytes(16)
                    room.host_deadline = time.monotonic() + 25
                    room.board.udp = None
                self.next_room += 1
                self.rooms[room.id] = room
            elif kind == b'OLJ1' and len(body) == 4:
                room = self.rooms.get(struct.unpack('<I', body)[0])
                if room is None or room.state != 0 or (room.listed_count if room.host_mode == 3 else len(room.members)) >= max_players_for_game(room.game):
                    self.error(c, 'Lobby unavailable, already started, or full.')
                    return
                if not c['mask'] & (1 << room.game):
                    self.error(c, 'Install the selected ROM (and parent) in your ROM folder first.')
                    return
                if getattr(room.board, 'host_udp_port', 0) and not c.get('host_capable'):
                    self.error(c, 'This room uses creator-hosted UDP. Update your emulator to r16 or newer.')
                    return
                if room.host_mode == 2 and not c.get('full_host_capable'):
                    self.error(c, 'This room self-hosts TCP and UDP gameplay. Update to r17 or newer.')
                    return
                if room.host_mode == 3:
                    if not c.get('room_host_capable') or not room.directory_ready:
                        self.error(c, 'Hosted room unavailable or client needs r18 update.')
                        return
                    self.handoff(c, room)
                    return
                if room.game == INDY500_GAME and room.options & 512 and not c.get('indy_nocpu_capable'):
                    self.error(c, 'Update this client: INDY 500 real players only is enabled.')
                    return
                if room.game == INDY500_GAME and room.options and not c.get('indy_room_capable'):
                    self.error(c, 'Update this client: INDY 500 room settings are enabled.')
                    return
                if room.options & 2 and not c.get('native_capable'):
                    self.error(c, 'Update this client: native room settings are enabled.')
                    return
                if room.game == 0 and room.options & 1 and not c.get('hornet_capable'):
                    self.error(c, 'Update this client: Hornet is enabled in this room.')
                    return
                if base_game(room.game) < 4 and room.options & 512 and not c.get('race_capable'):
                    self.error(c, 'Update this client: Real players only is enabled in this room.')
                    return
                if base_game(room.game) < 4 and room.options & 256 and not c.get('race_capable'):
                    self.error(c, 'Update this client: collisions are disabled in this room.')
                    return
                if room.options & VIDEO60_OPTION and not supports_room_video(room.game, c):
                    self.error(c, 'Update this client: 60 Hz video is enabled in this room.')
                    return
                if room.options and not c.get('options_capable'):
                    self.error(c, 'Update this client: Secret Cars is enabled in this room.')
                    return
                c['native_car'] = first_free_car(room)
                room.members.append(c)
            else:
                raise ValueError('invalid create/join command')
            c['room'] = room.id
            self.broadcast()
            if kind in (b'OLC3', b'OLC4') and room.host_mode in (2, 3):
                self.send(c, b'OHP1', struct.pack('<II16s', room.id, room.host_port, room.host_probe))
                self.post_room_chat(room, 0, 'System', 'Testing self-host TCP/UDP reachability and attempting UPnP. Please wait...')
                self.notify()
            if kind == b'OLJ1':
                self.replay_room_chat(c, room)
            if self.autostart and len(room.members) >= min(self.autostart, max_players_for_game(room.game)) and room.state == 0:
                self.authorize(room, f'autostart at {len(room.members)} cabinets')
            return
        if kind == b'OLT1' and len(body) == 4:
            room = self.rooms.get(struct.unpack('<I', body)[0])
            if room is None or room.members[0] is not c or c['room'] != room.id:
                self.error(c, 'Only this lobby\'s master can Start Link.')
                return
            max_players = max_players_for_game(room.game)
            if room.host_checking or room.state != 0 or not 1 <= len(room.members) <= max_players:
                self.error(c, f'Start Link needs 1-{max_players} joined cabinets in a waiting lobby.')
                return
            self.authorize(room, 'master authorized Start Link')
            return
        raise ValueError('unknown/malformed lobby command')

    async def control(self, reader, writer, body, host_capable=False, full_host_capable=False,
                      room_host_capable=False, indy_available=False, indy_room=False, srallyc_available=False,
                      daytona_flags=None, model2_video_flags=None, sgt24h_available=False, sgt24h_flags=None,
                      indy_nocpu=False):
        if len(body) != HELLO.size:
            raise ValueError('lobby hello size')
        version, mask, enabled, name = HELLO.unpack(body)
        # Capability bits: 1 AsyncNet, 2 room options, 4 native settings, 8 adaptive tick rate, 16 Hornet,
        # 32 race options, 64 star fan-out, 128 ping (OLQ2 poll / OLP2 echo / ORP1 rows), 256 Video60 room option.
        if version != VERSION or enabled & ~511 or mask & ~MODEL3_MASK or len(self.clients) >= 64:
            raise ValueError('lobby version/limit/flags')
        model2_video = model2_video_flags is not None and (enabled & (6 | VIDEO_CAPABILITY)) == (6 | VIDEO_CAPABILITY)
        if model2_video:
            # Native-title availability is still in the HEL1 text, not the
            # Model 3 OEH6 ROM mask: Indy=1, Rev C=2, Daytona Rev A=4.
            indy_available = indy_room = bool(model2_video_flags & 1)
            srallyc_available = bool(model2_video_flags & 2)
            daytona_flags = model2_video_flags & 3 if model2_video_flags & 4 else None
        # The hello text opts into game ID 9; the OEH6 body remains compatible
        # with v1 relays and creator-hosted rooms that only know Model 3.
        if indy_available:
            mask |= INDY500_BIT
        srallyc_capable = srallyc_available and (enabled & 6) == 6
        if srallyc_capable:
            mask |= SRALLYC_BIT
        daytona_capable = daytona_flags is not None and (enabled & 6) == 6
        if daytona_capable:
            mask |= DAYTONA_BIT
        sgt24h_capable = sgt24h_available and (enabled & 6) == 6
        if sgt24h_capable:
            mask |= SGT24H_BIT
        c = dict(id=self.next_client, writer=writer, name=text(name, 'Player'), mask=mask, async_=bool(enabled & 1), room=0)
        c['options_capable'] = bool(enabled & 2)
        c['native_capable'] = bool(enabled & 4)
        c['srallyc_capable'] = srallyc_capable
        c['daytona_capable'] = daytona_capable
        c['sgt24h_capable'] = sgt24h_capable
        c['indy_room_capable'] = indy_available and indy_room and (enabled & 6) == 6
        c['indy_nocpu_capable'] = indy_nocpu and c['indy_room_capable'] and model2_video
        c['hornet_capable'] = bool(enabled & 16)  # course-selection semantics; old car shortcut is not compatible
        c['race_capable'] = bool(enabled & 32)
        c['star_capable'] = bool(enabled & 64)  # accepts RLS1: the relay fans ring segments out, the client does not forward
        c['adaptive_capable'] = bool(enabled & ADAPTIVE_CAPABILITY)  # accepts RLT2 and mid-session RLT1, reports UDP feedback
        c['ping_capable'] = bool(enabled & 128)  # polls with OLQ2 and shows ORP1 pings in the room
        c['video_capable'] = bool(enabled & VIDEO_CAPABILITY)
        c['model2_video_capable'] = model2_video
        c['ping_ms'] = 0
        c['async'] = c.pop('async_')
        c['host_capable'] = host_capable
        c['full_host_capable'] = full_host_capable
        c['room_host_capable'] = room_host_capable
        c['ip'] = writer.get_extra_info('peername')[0]
        self.next_client += 1
        self.clients[c['id']] = c
        if sgt24h_capable:
            prefix = b'Supermodel Online lobby v1 SGT24H3 ' if c['indy_nocpu_capable'] else b'Supermodel Online lobby v1 SGT24H2 '
            greeting = (prefix + bytes((ord('0')+sgt24h_flags,))) if sgt24h_flags is not None else SGT24H_RELAY_HELLO
        elif model2_video:
            prefix = b'Supermodel Online lobby v1 M2VIDEO2 ' if c['indy_nocpu_capable'] else MODEL2_VIDEO_RELAY_HELLO
            greeting = prefix + bytes((ord('0') + model2_video_flags,))
        elif daytona_capable:
            greeting = DAYTONA_RELAY_HELLO + bytes((ord('0') + daytona_flags,))
        elif srallyc_capable:
            greeting = BOTH_MODEL2_RELAY_HELLO if c['indy_room_capable'] else SRALLYC_RELAY_HELLO
        else:
            greeting = INDY500_ROOM_RELAY_HELLO if c['indy_room_capable'] else RELAY_HELLO if indy_available else b'Supermodel Online lobby v1'
        writer.write(frame(b'HEL1', greeting))
        self.snapshot(c)
        self.replay_lounge_chat(c)
        try:
            window, count = time.monotonic(), 0
            while True:
                kind, body, _ = await asyncio.wait_for(read_frame(reader), 30)
                now = time.monotonic()
                if now - window > 1:
                    window, count = now, 0
                count += 1
                if count > 24:
                    raise ValueError('lobby request rate exceeded')
                await self.command(c, kind, body)
                if writer.transport.get_write_buffer_size() > 32768:
                    await asyncio.wait_for(writer.drain(), 5)
        finally:
            self.clients.pop(c['id'], None)
            await self.leave(c, dropped=True)

    async def chat_session(self, reader, writer, body):
        if len(body) != CHAT_JOIN.size:
            await self.legacy.reject(writer, 2)
            return
        version, ticket, raw_name = CHAT_JOIN.unpack(body)
        room = self.tickets.get(ticket)
        if room is None or room.state not in (1, 2) or version != VERSION or ticket == bytes(16):
            await self.legacy.reject(writer, 2)
            return
        # A reconnect replaces the SAME authenticated cabinet, even in a full room.
        for old_writer, old_client in tuple(room.chat_clients.items()):
            if old_client['ticket'] == ticket:
                room.chat_clients.pop(old_writer, None)
                old_writer.close()
        if len(room.chat_clients) >= 16:
            await self.legacy.reject(writer, 1)
            return
        car, lobby_name = room.ticket_meta.get(ticket, (0, ''))
        assigned_name = lobby_name or chat_text(raw_name) or (f'Car {car}' if car else 'Player')
        cc = dict(writer=writer, car=car, name=assigned_name, ticket=ticket)
        room.chat_clients[writer] = cc
        writer.write(frame(b'HEL1', b'Supermodel Online chat v1') +
                     frame(b'RLC2', CHAT_WELCOME.pack(room.id, car, len(room.members), chat_fixed(assigned_name, 32), fixed(room.title, 64))))
        self.replay_room_chat(cc, room)
        if writer.transport.get_write_buffer_size() > 32768:
            await asyncio.wait_for(writer.drain(), 5)
        try:
            window, count = time.monotonic(), 0
            while True:
                kind, payload, _ = await asyncio.wait_for(read_frame(reader), 40)
                now = time.monotonic()
                if now - window > 1:
                    window, count = now, 0
                count += 1
                if count > 24:
                    raise ValueError('chat request rate exceeded')
                if kind == b'OLP1' and not payload:
                    self.send(cc, b'OLK1')
                elif kind == b'OLH4' and len(payload) == 4:
                    status, = struct.unpack('<I', payload)
                    if room.host_mode != 2 or car != 1 or status not in (1, 2, 3): raise ValueError('invalid host status')
                    room.host_last = now
                    if status == 3: self.host_failed(room, 'Self-host gameplay link closed.')
                    elif status == 2 and room.state == 1:
                        room.state = 2
                        self.broadcast()
                        self.notify()
                elif kind == b'OLR1' and len(payload) == 8:
                    rank, active = struct.unpack('<II', payload)
                    if active not in (0, 1) or (active and not 1 <= rank <= 40) or (not active and rank):
                        raise ValueError('invalid native standing')
                    if room.id not in self.rooms or room.state not in (1, 2):
                        raise ValueError('closed standings room')
                    # Ticket, NOT a sender-supplied cabinet or name, owns this row.
                    room.rank_updates[ticket] = (rank, now, writer)
                    rows = []
                    for rt, (rcar, rname) in sorted(room.ticket_meta.items(), key=lambda item: item[1][0]):
                        update = room.rank_updates.get(rt)
                        rrank = update[0] if update and now - update[1] <= 2.0 else 0
                        rows.append(struct.pack('<II32s', rcar, rrank, chat_fixed(rname, 32)))
                    # One response/request, not N broadcasts/request: O(N) bandwidth.
                    self.send(cc, b'OLB1', struct.pack('<I', len(rows)) + b''.join(rows))
                elif kind == b'OLS1' and len(payload) == CHAT_SEND.size:
                    if room.id in self.rooms and room.state in (1, 2):
                        self.post_room_chat(room, car, assigned_name, chat_text(payload))
                elif kind == b'OLX1' and not payload:
                    # Master's explicit end: everyone else returns to Online.
                    if car == 1 and room.id in self.rooms:
                        room.normal_end = True
                        await self.destroy(room, 'Session ended. Create a new lobby to play again.')
                else:
                    raise ValueError('unknown/malformed chat command')
                if writer.transport.get_write_buffer_size() > 32768:
                    await asyncio.wait_for(writer.drain(), 5)
        finally:
            room.chat_clients.pop(writer, None)
            update = room.rank_updates.get(ticket)
            if update and update[2] is writer:
                room.rank_updates.pop(ticket, None)
            if room.id in self.rooms and not any(o['ticket'] == ticket for o in room.chat_clients.values()):
                self.post_room_chat(room, 0, 'System', f'{assigned_name} disconnected')

    async def handle(self, reader, writer):
        task = asyncio.current_task()
        self.tasks.add(task)
        self.connections.add(writer)
        try:
            if len(self.connections) > 256:
                return
            tune_socket(writer)
            first = await asyncio.wait_for(read_frame(reader), 10)
            if first[0] != b'HEL1':
                raise ValueError('expected Hello')
            second = await asyncio.wait_for(read_frame(reader), 10)
            if second[0] == b'RLJ1':
                self.log('Direct legacy relay registration rejected: update Supermodel and use the Online GUI.')
                await self.legacy.reject(writer, 6)
            elif second[0] == b'ODA1':
                self.directory_advertisement(writer, second[1])
                await writer.drain()
            elif second[0] == b'OEH6':
                sgt_new = next((i for i in range(8) if first[1] == b'Supermodel Online SGT24H3 ' + bytes((ord('0')+i,))), None)
                video_new = next((i for i in range(1, 8) if first[1] == b'Supermodel Online M2VIDEO2 ' + bytes((ord('0')+i,))), None)
                sgt_flags = sgt_new if sgt_new is not None else next((i for i in range(8) if first[1] == b'Supermodel Online SGT24H2 ' + bytes((ord('0')+i,))), None)
                flags = next((i for i in range(4) if first[1] == DAYTONA_HELLO + bytes((ord('0') + i,))), None)
                video_flags = video_new if video_new is not None else next((i for i in range(1, 8) if first[1] == MODEL2_VIDEO_HELLO + bytes((ord('0') + i,))), None)
                indy = bool(flags is not None and flags & 1)
                rally = bool(flags is not None and flags & 2)
                await self.control(reader, writer, second[1], True, True, True,
                                   indy_available=indy or first[1] in (INDY500_HELLO, INDY500_ROOM_HELLO, BOTH_MODEL2_HELLO),
                                   indy_room=indy or first[1] in (INDY500_ROOM_HELLO, BOTH_MODEL2_HELLO),
                                   srallyc_available=rally or first[1] in (SRALLYC_HELLO, BOTH_MODEL2_HELLO),
                                   daytona_flags=flags, model2_video_flags=sgt_flags if sgt_flags is not None else video_flags,
                                   sgt24h_available=first[1] == SGT24H_HELLO or sgt_flags is not None, sgt24h_flags=sgt_flags,
                                   indy_nocpu=bool((sgt_new is not None and sgt_new & 1) or (video_new is not None and video_new & 1)))
            elif second[0] == b'RLC1':
                await self.chat_session(reader, writer, second[1])
            elif second[0] in (b'RLJ2', b'RLJ3') and len(second[1]) == JOIN2.size:
                version, channel, nonce, guid, ticket = JOIN2.unpack(second[1])
                room = self.tickets.get(ticket)
                if (room is None or room.host_mode in (2, 3) or room.state != 1 or version != VERSION or channel not in (0, 1)
                        or guid != GAMES[room.game][1] or nonce == bytes(16)
                        or (room.game in MODEL2_GAMES and second[0] != b'RLJ2')):
                    await self.legacy.reject(writer, 2)
                    return
                # Room nonce is the reserved ticket, never user-selected join order.
                body = JOIN.pack(version, channel, ticket, guid)
                registration = b'RLJ3' if second[0] == b'RLJ3' else b'RLJ1'
                await room.board.handle(reader, writer, (first, (registration, body, frame(registration, body))))
            else:
                raise ValueError('unknown registration; update relay/client together')
        except (asyncio.IncompleteReadError, ConnectionError, OSError, asyncio.TimeoutError, ValueError) as exc:
            self.log(f'ONLINE connection closed: {type(exc).__name__}')
        finally:
            writer.close()
            with contextlib.suppress(OSError, asyncio.TimeoutError):
                await asyncio.wait_for(writer.wait_closed(), 2)
            self.connections.discard(writer)
            self.tasks.discard(task)

    async def monitor(self):
        wakeup = self._wakeup
        while True:
            rooms = tuple(self.rooms.values())
            now = time.monotonic()
            deadlines = [r.deadline for r in rooms if r.state in (1, 3) and not (r.host_mode == 3 and r.directory_ready)]
            deadlines += [r.host_deadline for r in rooms if r.host_checking]
            if any(r.host_mode == 3 and r.directory_ready for r in rooms): deadlines.append(now + 1)
            if deadlines:
                timeout = max(0.005, min(1.0, min(deadlines) - now))
            elif any(r.state == 2 for r in rooms):
                timeout = 1.0
            else:
                timeout = None
            if wakeup is not None:
                if not wakeup.is_set():
                    if timeout is None:
                        await wakeup.wait()
                    else:
                        with contextlib.suppress(asyncio.TimeoutError):
                            await asyncio.wait_for(wakeup.wait(), timeout)
                wakeup.clear()
            else:
                await asyncio.sleep(0.05)
            for room in tuple(self.rooms.values()):
                if room.host_mode == 3 and room.directory_ready:
                    if room.state == 3 or time.monotonic() - room.host_last > 12:
                        await self.destroy(room, 'Directory listing expired.')
                    continue
                if room.state == 0 and room.host_checking and time.monotonic() >= room.host_deadline:
                    await self.host_fallback(room, 'host preparation timed out')
                if room.host_mode == 2 and room.state in (1, 2):
                    if (room.state == 1 and time.monotonic() >= room.deadline) or (room.state == 2 and time.monotonic() - room.host_last > 15):
                        self.host_failed(room, 'Self-host launch or management connection timed out.')
                    continue
                if room.state == 1:
                    if room.board.failed or len(room.board.players) != len(room.members) or time.monotonic() >= room.deadline:
                        room.board.fail('GUI launch failed/disconnected/timed out; create a new lobby and restart all clients')
                        room.state, room.deadline = 3, time.monotonic() + 15
                        self.broadcast()
                    elif all(len(channels) == 2 for channels in room.board.players.values()):
                        if await room.board.start():
                            room.state = 2
                        else:
                            room.state, room.deadline = 3, time.monotonic() + 15
                        self.broadcast()
                elif room.state == 2 and room.board.failed:
                    room.state, room.deadline = 3, time.monotonic() + 15
                    self.broadcast()
                elif room.state == 3 and time.monotonic() >= room.deadline:
                    await self.destroy(room, 'Session ended. Create a new lobby to play again.')

    async def close(self):
        if self.monitor_task:
            self.monitor_task.cancel()
            await asyncio.gather(self.monitor_task, return_exceptions=True)
        for writer in tuple(self.connections):
            writer.close()
        tasks = tuple(self.tasks)
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        for room in tuple(self.rooms.values()):
            await self.destroy(room, 'Relay stopped.')

''',{name:globals()[name] for name in ('Room','frame','read_frame','tune_socket','JOIN','VERSION','DEFAULT_TICK_RATE','ADAPTIVE_CAPABILITY','VIDEO_CAPABILITY','VIDEO60_OPTION','INDY500_GUID','INDY500_MAX_CABINETS','SRALLYC_GUID','SRALLYC_MAX_CABINETS','DAYTONA_GUID','DAYTONA_MAX_CABINETS','SGT24H_GUID','SGT24H_MAX_CABINETS','REPO_VERSION','REPO_HASH')})

# Public namespaces for source tests/tools; compatibility names are in memory
# only. None of these modules is a separate file or relay launcher.
lobby=online_lobby
udp=relay_udp
sys.modules['relay_udp']=relay_udp
sys.modules['online_lobby']=online_lobby
sys.modules['online_lobby_eight_research']=online_lobby

if __name__ == '__main__':
    print('Rally split relay: 4-player and 8-player rooms are separate; update all clients and relay together.',flush=True)
    main()
