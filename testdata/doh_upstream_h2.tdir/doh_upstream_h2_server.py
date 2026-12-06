# DNS-over-HTTPS test server for the HTTP/2 upstream tests.
# Needs the Python 'h2' package (hyper-h2).
# usage: doh_upstream_h2_server.py cert key logfile role=port ...
# roles:
#   mux     h2, behaviour per :path (see answer_request)
#   mcs1    h2, SETTINGS_MAX_CONCURRENT_STREAMS 1; a request while
#           another one is open is logged as VIOLATION and refused
#   goaway  h2; the first connection sends GOAWAY at the third request,
#           with last_stream_id the second request, and answers only
#           the streams up to that id
#   silent  h2; the first request for a /gosilent name makes the
#           connection silent: nothing is sent on it any more
#   reset   h2; the first request for a /reset name resets the TCP
#           connection
#   h1      ALPN http/1.1 only, HTTP/1.1 DoH with Content-Length
#   nosettings  TLS with ALPN h2, then nothing at all, not even the
#           server's SETTINGS; logs when the client closes
# The first request for a name on path /holdgo is held; 0.6 s later the
# server sends GOAWAY with that stream as last_stream_id, and answers it
# 0.4 s after that.
# A first label "d<msec>x..." delays the answer by that many msec.
# A PING from the client is logged; h2 answers it.
# The log has one line per event, with the msec since the start.
import asyncio
import re
import socket
import ssl
import struct
import sys
import time

import h2.config
import h2.connection
import h2.events
import h2.exceptions
import h2.settings
from h2.errors import ErrorCodes
from h2.settings import SettingCodes
from hyperframe.frame import GoAwayFrame

START = time.time()
LOG = None
# qnames that already had their one-time fault
FAULTED = set()
# connection counter per port
CONNS = {}


def ms():
    return int((time.time() - START) * 1000)


def log(msg):
    LOG.write("t=%d %s\n" % (ms(), msg))
    LOG.flush()


def parse_query(q):
    """return (id, qname, qtype, end of question) or None"""
    if len(q) < 12:
        return None
    qid, flags, qd = struct.unpack('>HHH', q[:6])
    if qd != 1:
        return None
    i, labels = 12, []
    while i < len(q):
        n = q[i]
        if n == 0:
            i += 1
            break
        if n & 0xc0:
            return None
        labels.append(q[i + 1:i + 1 + n].decode('ascii', 'replace'))
        i += 1 + n
    if i + 4 > len(q):
        return None
    qtype = struct.unpack('>H', q[i:i + 2])[0]
    return qid, '.'.join(labels).lower() + '.', qtype, i + 4


def make_answer(q, mismatch=False):
    """a NOERROR answer to the query q: A 192.0.2.1 TTL 300, or NODATA
    for other types; with mismatch, the question is another name"""
    p = parse_query(q)
    qid, qname, qtype, end = p
    question = q[12:end]
    if mismatch:
        question = b'\x05other' + question
    flags = 0x8000 | (struct.unpack('>H', q[2:4])[0] & 0x0100) | 0x0080
    if qtype == 1:
        hdr = struct.pack('>HHHHHH', qid, flags, 1, 1, 0, 0)
        rr = b'\xc0\x0c' + struct.pack('>HHIH', 1, 1, 300, 4) + \
            bytes([192, 0, 2, 1])
        return hdr + question + rr
    hdr = struct.pack('>HHHHHH', qid, flags, 1, 0, 0, 0)
    return hdr + question


def delay_of(qname):
    m = re.match(r'^d(\d+)x', qname)
    return int(m.group(1)) / 1000.0 if m else 0.0


def first_time(path, qname):
    """true the first time this fault is asked for this name"""
    key = path + ' ' + qname
    if key in FAULTED:
        return False
    FAULTED.add(key)
    return True


class LaxH2(h2.connection.H2Connection):
    """the server checks MAX_CONCURRENT_STREAMS itself, so that a
    violation is logged instead of failing the connection"""
    @property
    def open_inbound_streams(self):
        h2.connection.H2Connection.open_inbound_streams.fget(self)
        return 0


class H2Conn:
    def __init__(self, role, port, reader, writer):
        self.role, self.port = role, port
        self.reader, self.writer = reader, writer
        CONNS[port] = CONNS.get(port, 0) + 1
        self.id = CONNS[port]
        self.tag = "port=%d conn=%d" % (port, self.id)
        cfg = h2.config.H2Configuration(client_side=False,
                                        header_encoding='utf-8')
        self.conn = LaxH2(config=cfg)
        if role == 'mcs1':
            self.conn.local_settings = h2.settings.Settings(
                client=False, initial_values={
                    SettingCodes.MAX_CONCURRENT_STREAMS: 1,
                    SettingCodes.MAX_HEADER_LIST_SIZE: 65536})
        self.streams = {}   # stream id -> [headers, body]
        self.open = set()   # requests received and not yet finished
        self.maxopen = 0
        self.nreq = 0
        self.silent = False
        self.dead = False
        self.acked = False
        self.goaway_last = None
        self.client_goaway = False
        self.last_out = time.time()
        self.window = asyncio.Event()
        self.tasks = set()

    def flush(self):
        data = self.conn.data_to_send()
        if data and not self.silent and not self.dead:
            self.writer.write(data)
            self.last_out = time.time()

    def spawn(self, coro):
        t = asyncio.ensure_future(coro)
        self.tasks.add(t)
        t.add_done_callback(self.tasks.discard)

    async def run(self):
        self.conn.initiate_connection()
        self.flush()
        why = "eof"
        try:
            while not self.dead:
                data = await self.reader.read(65535)
                if not data:
                    break
                if self.silent:
                    continue
                try:
                    events = self.conn.receive_data(data)
                except h2.exceptions.ProtocolError as e:
                    log("PROTOERR %s %s" % (self.tag, e))
                    why = "protoerr"
                    self.flush()
                    break
                for ev in events:
                    self.event(ev)
                self.flush()
        except (ConnectionError, ssl.SSLError, OSError) as e:
            why = "error %s" % type(e).__name__
        for t in list(self.tasks):
            t.cancel()
        log("CLOSED %s why=%s open=%d maxopen=%d silent=%d "
            "goaway_from_client=%d idle_ms=%d" % (
                self.tag, why, len(self.open), self.maxopen,
                int(self.silent), int(self.client_goaway),
                int((time.time() - self.last_out) * 1000)))
        if not self.dead:
            self.dead = True
            try:
                self.writer.close()
            except Exception:
                pass

    def event(self, ev):
        if isinstance(ev, h2.events.RequestReceived):
            sid = ev.stream_id
            self.streams[sid] = [dict(ev.headers), b'']
            if self.role == 'mcs1' and self.open:
                log("VIOLATION %s sid=%d open=%d acked=%d" % (
                    self.tag, sid, len(self.open), int(self.acked)))
                self.conn.reset_stream(sid, ErrorCodes.REFUSED_STREAM)
                del self.streams[sid]
                return
            self.open.add(sid)
            self.maxopen = max(self.maxopen, len(self.open))
        elif isinstance(ev, h2.events.DataReceived):
            if ev.stream_id in self.streams:
                self.streams[ev.stream_id][1] += ev.data
            self.conn.acknowledge_received_data(
                ev.flow_controlled_length, ev.stream_id)
        elif isinstance(ev, h2.events.StreamEnded):
            if ev.stream_id in self.streams:
                self.request(ev.stream_id)
        elif isinstance(ev, h2.events.StreamReset):
            log("RST %s sid=%d error=%d" % (self.tag, ev.stream_id,
                                            int(ev.error_code)))
            self.open.discard(ev.stream_id)
            self.streams.pop(ev.stream_id, None)
        elif isinstance(ev, h2.events.SettingsAcknowledged):
            self.acked = True
        elif isinstance(ev, h2.events.PingReceived):
            # h2 sends the PING ACK itself
            log("PING %s" % self.tag)
        elif isinstance(ev, h2.events.WindowUpdated):
            self.window.set()
        elif isinstance(ev, h2.events.ConnectionTerminated):
            self.client_goaway = True
            log("GOAWAYFROMCLIENT %s error=%d" % (
                self.tag, int(ev.error_code)))

    def request(self, sid):
        hdrs, body = self.streams[sid]
        self.nreq += 1
        p = parse_query(body)
        qid, qname = (p[0], p[1]) if p else (-1, '?')
        path = hdrs.get(':path', '')
        log("REQ %s sid=%d n=%d open=%d %s %s scheme=%s authority=%s "
            "ctype=%s accept=%s cl=%s bodylen=%d id=%d qname=%s" % (
                self.tag, sid, self.nreq, len(self.open),
                hdrs.get(':method'), path, hdrs.get(':scheme'),
                hdrs.get(':authority'), hdrs.get('content-type'),
                hdrs.get('accept'), hdrs.get('content-length'),
                len(body), qid, qname))
        if not p:
            self.respond(sid, '400', 'text/plain', b'bad query')
            return
        if self.role == 'goaway' and self.id == 1:
            if self.goaway_last is None and self.nreq == 3:
                # GOAWAY written directly: h2 refuses to send anything
                # after its own close_connection
                self.goaway_last = max(s for s in self.open if s < sid)
                f = GoAwayFrame(0)
                f.last_stream_id = self.goaway_last
                f.error_code = 0
                self.flush()
                self.writer.write(f.serialize())
                log("GOAWAY %s last_stream_id=%d" % (
                    self.tag, self.goaway_last))
            if self.goaway_last is not None and sid > self.goaway_last:
                log("IGNORED %s sid=%d qname=%s" % (self.tag, sid, qname))
                return
        if path == '/gosilent' and first_time(path, qname):
            log("SILENT %s sid=%d qname=%s" % (self.tag, sid, qname))
            self.silent = True
            return
        if path == '/reset' and first_time(path, qname):
            log("RESET %s sid=%d qname=%s open=%d" % (
                self.tag, sid, qname, len(self.open)))
            self.abort()
            return
        if path == '/stall' and first_time(path, qname):
            log("STALL %s sid=%d qname=%s" % (self.tag, sid, qname))
            return
        if path == '/holdgo' and first_time(path, qname):
            log("HOLDGO %s sid=%d qname=%s" % (self.tag, sid, qname))
            self.spawn(self.holdgo(sid, body))
            return
        if path == '/hold':
            # the response starts, the body never comes
            self.conn.send_headers(sid, [
                (':status', '200'),
                ('content-type', 'application/dns-message')])
            log("HOLD %s sid=%d qname=%s" % (self.tag, sid, qname))
            return
        self.spawn(self.answer(sid, path, body, delay_of(qname)))

    async def holdgo(self, sid, body):
        await asyncio.sleep(0.6)
        if self.dead:
            return
        # written directly, as for the goaway role
        f = GoAwayFrame(0)
        f.last_stream_id = sid
        f.error_code = 0
        self.flush()
        self.writer.write(f.serialize())
        log("GOAWAYHELD %s last_stream_id=%d" % (self.tag, sid))
        await asyncio.sleep(0.4)
        if self.dead or sid not in self.open:
            return
        self.respond(sid, '200', 'application/dns-message',
                     make_answer(body))
        log("HOLDGOANSWER %s sid=%d" % (self.tag, sid))

    def abort(self):
        sock = self.writer.get_extra_info('socket')
        try:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                            struct.pack('ii', 1, 0))
        except OSError:
            pass
        self.dead = True
        self.writer.transport.abort()

    async def answer(self, sid, path, body, delay):
        if delay:
            await asyncio.sleep(delay)
        if self.dead or self.silent or sid not in self.open:
            return
        ans = make_answer(body)
        try:
            if path == '/rst':
                self.conn.reset_stream(sid, ErrorCodes.INTERNAL_ERROR)
            elif path == '/refuse':
                self.conn.reset_stream(sid, ErrorCodes.REFUSED_STREAM)
            elif path == '/s500':
                self.respond(sid, '500', 'application/dns-message', ans)
            elif path == '/s301':
                self.respond(sid, '301', 'application/dns-message', ans)
            elif path == '/html':
                self.respond(sid, '200', 'text/html', ans)
            elif path == '/mismatch':
                self.respond(sid, '200', 'application/dns-message',
                             make_answer(body, mismatch=True))
            elif path == '/age':
                self.respond(sid, '200', 'application/dns-message', ans,
                             [('age', '100')])
            elif path == '/big':
                await self.respond_big(sid, ans)
                return
            else:
                self.respond(sid, '200', 'application/dns-message', ans)
        except h2.exceptions.StreamClosedError:
            pass
        self.open.discard(sid)
        self.streams.pop(sid, None)
        self.flush()

    def respond(self, sid, status, ctype, data, extra=()):
        hdrs = [(':status', status), ('content-type', ctype),
                ('content-length', str(len(data)))] + list(extra)
        self.conn.send_headers(sid, hdrs)
        self.conn.send_data(sid, data, end_stream=True)
        self.open.discard(sid)
        self.streams.pop(sid, None)
        self.flush()

    async def respond_big(self, sid, ans):
        """70000 bytes, more than RFC 8484 allows; respects the flow
        control windows"""
        data = ans + b'\0' * (70000 - len(ans))
        try:
            self.conn.send_headers(sid, [
                (':status', '200'),
                ('content-type', 'application/dns-message'),
                ('content-length', str(len(data)))])
            self.flush()
            while data and not self.dead:
                n = min(len(data), self.conn.local_flow_control_window(sid),
                        self.conn.max_outbound_frame_size)
                if n <= 0:
                    self.window.clear()
                    await self.window.wait()
                    continue
                self.conn.send_data(sid, data[:n],
                                    end_stream=(n == len(data)))
                data = data[n:]
                self.flush()
        except h2.exceptions.StreamClosedError:
            pass
        self.open.discard(sid)
        self.streams.pop(sid, None)
        self.flush()


async def serve_h1(port, reader, writer):
    """one HTTP/1.1 request per connection, Connection: close"""
    try:
        head = await reader.readuntil(b'\r\n\r\n')
        lines = head.decode('latin-1').split('\r\n')
        method, path, _ = lines[0].split(' ', 2)
        hdrs = {}
        for ln in lines[1:]:
            if ':' in ln:
                k, v = ln.split(':', 1)
                hdrs[k.strip().lower()] = v.strip()
        body = await reader.readexactly(int(hdrs.get('content-length',
                                                     '0')))
        p = parse_query(body)
        log("H1REQ port=%d %s %s host=%s qname=%s" % (
            port, method, path, hdrs.get('host'), p[1] if p else '?'))
        ans = make_answer(body)
        writer.write(("HTTP/1.1 200 OK\r\nContent-Type: "
                      "application/dns-message\r\nContent-Length: %d\r\n"
                      "Connection: close\r\n\r\n" % len(ans)).encode()
                     + ans)
        await writer.drain()
    except (asyncio.IncompleteReadError, ConnectionError, ValueError,
            ssl.SSLError, OSError) as e:
        log("H1EOF port=%d %s" % (port, type(e).__name__))
    writer.close()


def handler(role, port):
    async def cb(reader, writer):
        sslobj = writer.get_extra_info('ssl_object')
        alpn = sslobj.selected_alpn_protocol() if sslobj else None
        log("TLS port=%d role=%s alpn=%s" % (port, role, alpn))
        if role == 'h1':
            await serve_h1(port, reader, writer)
            return
        if role == 'nosettings':
            start = time.time()
            log("NOSETTINGS port=%d accepted alpn=%s" % (port, alpn))
            try:
                while await reader.read(65535):
                    pass
            except (ConnectionError, ssl.SSLError, OSError):
                pass
            log("NOSETTINGS port=%d closed after=%d" % (
                port, int((time.time() - start) * 1000)))
            writer.close()
            return
        if alpn != 'h2':
            log("NOH2 port=%d alpn=%s" % (port, alpn))
            writer.close()
            return
        c = H2Conn(role, port, reader, writer)
        log("CONN %s role=%s" % (c.tag, role))
        await c.run()
    return cb


async def main():
    global LOG
    cert, key, logfile = sys.argv[1:4]
    LOG = open(logfile, 'a')
    for spec in sys.argv[4:]:
        role, port = spec.split('=')
        port = int(port)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(cert, key)
        ctx.set_alpn_protocols(['http/1.1'] if role == 'h1'
                               else ['h2', 'http/1.1'])
        await asyncio.start_server(handler(role, port), '127.0.0.1', port,
                                   ssl=ctx, reuse_address=True)
    log("started")
    while True:
        await asyncio.sleep(3600)


if __name__ == '__main__':
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
