# DNS-over-HTTPS (RFC 8484) HTTP/1.1 test responder for doh_upstream.tdir.
# The behaviour is chosen by the request path, so every forward-zone in
# doh_upstream.conf exercises one case. A second port accepts TCP and never
# answers the TLS ClientHello (the handshake stall case).
#
# A third port is a plain DNS (UDP) server that answers every A query with
# 192.0.2.53; it stands in for the root hints in the forward-first test.
# Names under sub.zz. get a referral instead, to ns.sub.zz. with the glue
# 192.0.2.1 (TEST-NET-1, nothing answers there).
#
# A fourth port is a TLS server that negotiates ALPN h2 and then never
# sends a byte: an HTTP/2 server that is silent (the decommission case).
# The main TLS port offers no ALPN, so the resolver falls back to HTTP/1.1.
#
# usage: doh_upstream_responder.py cert key tlsport stallport plainport
#	logfile [silentport]
#
# Log lines (one per event), used by doh_upstream.test:
#   REQ <path> id=<dns id> cl=<content-length> host=.. ctype=.. accept=..
#       conn=.. bodylen=.. active=<now on this path> max=<max on this path>
#   PEERCLOSED <path> after=<msec>   the resolver closed a held connection
#   STALL accepted / STALL closed after=<msec>
#   PLAIN <qname>                    a plain DNS query on the plain port
#   TLS alpn=<protocol or None>      a TLS handshake on the main port
#   SILENT accepted alpn=.. / SILENT closed after=<msec>
import select
import socket
import ssl
import struct
import sys
import threading
import time

CERT, KEY = sys.argv[1], sys.argv[2]
PORT, STALLPORT = int(sys.argv[3]), int(sys.argv[4])
PLAINPORT = int(sys.argv[5])
LOG = sys.argv[6]
SILENTPORT = int(sys.argv[7]) if len(sys.argv) > 7 else 0

lock = threading.Lock()
active = {}
maxactive = {}


def log(msg):
    with lock:
        with open(LOG, 'a') as f:
            f.write('%.3f %s\n' % (time.time(), msg))


def question_end(q):
    p = 12
    while q[p]:
        p += q[p] + 1
    return p + 1 + 4


def answer(q, mode):
    """build the DNS response for query q"""
    qend = question_end(q)
    question = q[12:qend]
    qname_first = q[13:13 + q[12]].lower()
    qtype = struct.unpack('>H', q[qend - 4:qend - 2])[0]
    if mode == 'mismatch':
        question = b'\x05other\x04test\x00' + q[qend - 4:qend]
    if qname_first.startswith(b'nx'):
        hdr = struct.pack('>HHHHHH', 0, 0x8183, 1, 0, 0, 0)
        return hdr + question
    hdr = struct.pack('>HHHHHH', 0, 0x8180, 1, 1, 0, 0)
    if mode == 'big' or qtype == 16:
        # a TXT RR over 4 KB
        txt = b''.join(bytes([200]) + b'x' * 200 for _ in range(25))
        rr = b'\xc0\x0c' + struct.pack('>HHIH', 16, 1, 300, len(txt)) + txt
    elif qtype == 28:
        rr = b'\xc0\x0c' + struct.pack('>HHIH', 28, 1, 300, 16) + \
            bytes([0x20, 0x01, 0x0d, 0xb8] + [0] * 11 + [1])
    else:
        rr = b'\xc0\x0c' + struct.pack('>HHIH', 1, 1, 300, 4) + \
            bytes([192, 0, 2, 1])
    return hdr + question + rr


def hold_until_closed(conn, path, limit):
    """keep the connection open without answering, until the peer
    closes it or the limit passes"""
    start = time.time()
    raw = conn
    while time.time() - start < limit:
        try:
            r, _, _ = select.select([raw], [], [], 0.2)
            if r:
                d = conn.recv(4096)
                if not d:
                    break
        except Exception:
            break
    else:
        return
    log('PEERCLOSED /%s after=%d' % (path, (time.time() - start) * 1000))


def handle(conn):
    data = b''
    while b'\r\n\r\n' not in data:
        d = conn.recv(4096)
        if not d:
            return
        data += d
    head, body = data.split(b'\r\n\r\n', 1)
    lines = head.decode('latin1').split('\r\n')
    hdrs = {}
    for line in lines[1:]:
        if ':' in line:
            k, v = line.split(':', 1)
            hdrs[k.strip().lower()] = v.strip()
    cl = int(hdrs.get('content-length', '0'))
    while len(body) < cl:
        d = conn.recv(4096)
        if not d:
            break
        body += d
    path = lines[0].split(' ')[1]
    mode = path.strip('/')
    qid = struct.unpack('>H', body[:2])[0] if len(body) >= 2 else -1
    with lock:
        active[mode] = active.get(mode, 0) + 1
        maxactive[mode] = max(maxactive.get(mode, 0), active[mode])
        a, m = active[mode], maxactive[mode]
    try:
        log('REQ %s %s id=%d cl=%s host=%s ctype=%s accept=%s conn=%s '
            'bodylen=%d active=%d max=%d' % (
                lines[0].split(' ')[0], path, qid,
                hdrs.get('content-length'), hdrs.get('host'),
                hdrs.get('content-type'), hdrs.get('accept'),
                hdrs.get('connection'), len(body), a, m))
        respond(conn, mode, body)
    finally:
        # counted until the response is sent: the resolver starts the
        # next query only after it has read this one
        with lock:
            active[mode] -= 1
    # give the resolver time to read before the close
    time.sleep(0.05)


def respond(conn, mode, body):
    if mode == 'slow':
        # never answer; report when the resolver gives up
        hold_until_closed(conn, mode, 60)
        return
    if mode == 'wait':
        # a short delay, so that concurrent queries overlap
        time.sleep(0.1)
    r = answer(body, mode)
    st = b'HTTP/1.1 200 OK'
    ct = b'Content-Type: application/dns-message'
    if mode == 'trickle':
        msg = st + b'\r\n' + ct + b'\r\nContent-Length: %d\r\n\r\n' % \
            len(r) + r
        for i in range(len(msg)):
            conn.sendall(msg[i:i + 1])
            time.sleep(0.5)
        return
    extra = b''
    if mode == '400' or mode == 'sub400':
        st = b'HTTP/1.1 400 Bad Request'
    if mode == '505':
        st = b'HTTP/1.1 505 HTTP Version Not Supported'
    if mode == 'http10':
        st = b'HTTP/1.0 200 OK'
    if mode == 'html':
        ct = b'Content-Type: text/html'
    if mode == 'age':
        extra = b'Age: 100\r\n'
    if mode == 'lc':
        msg = st + b'\r\ncontent-type:application/dns-message\r\n' + \
            b'content-length:%d\r\n\r\n' % len(r) + r
    elif mode == 'chunked':
        half = len(r) // 2
        msg = st + b'\r\n' + ct + b'\r\nTransfer-Encoding: chunked\r\n\r\n' + \
            b'%x\r\n' % half + r[:half] + b'\r\n' + \
            b'%x\r\n' % (len(r) - half) + r[half:] + b'\r\n0\r\n\r\n'
    elif mode == 'close':
        # close-delimited body: no Content-Length, no chunked encoding
        msg = st + b'\r\n' + ct + b'\r\nConnection: close\r\n\r\n' + r
    elif mode == 'trunc':
        # Content-Length promises more than is sent before the close
        msg = st + b'\r\n' + ct + b'\r\nContent-Length: %d\r\n\r\n' % \
            (len(r) + 50) + r
    elif mode == 'huge':
        msg = st + b'\r\n' + ct + b'\r\nContent-Length: 70000\r\n\r\n' + \
            r + b'\0' * (70000 - len(r))
    elif mode == 'hugechunked':
        # a body over 65535 bytes without a Content-Length up front
        pad = r + b'\0' * (70000 - len(r))
        msg = st + b'\r\n' + ct + b'\r\nTransfer-Encoding: chunked\r\n\r\n'
        for i in range(0, len(pad), 16384):
            part = pad[i:i + 16384]
            msg += b'%x\r\n' % len(part) + part + b'\r\n'
        msg += b'0\r\n\r\n'
    else:
        msg = st + b'\r\n' + ct + b'\r\n' + extra + \
            b'Content-Length: %d\r\n\r\n' % len(r) + r
    conn.sendall(msg)


def tls_server():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', PORT))
    s.listen(256)
    while True:
        c, _ = s.accept()

        def run(c=c):
            try:
                c.settimeout(70)
                t = ctx.wrap_socket(c, server_side=True)
            except Exception as e:
                log('TLSFAIL %r' % (e,))
                c.close()
                return
            # no ALPN here: an HTTP/2 client falls back to HTTP/1.1
            log('TLS alpn=%s' % (t.selected_alpn_protocol(),))
            try:
                handle(t)
            except Exception as e:
                log('ERR %r' % (e,))
            finally:
                try:
                    t.close()
                except Exception:
                    pass
        threading.Thread(target=run, daemon=True).start()


def stall_server():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', STALLPORT))
    s.listen(256)
    while True:
        c, _ = s.accept()
        log('STALL accepted')

        def run(c=c):
            # read the ClientHello and never answer it
            start = time.time()
            try:
                while time.time() - start < 60:
                    r, _, _ = select.select([c], [], [], 0.2)
                    if r and not c.recv(4096):
                        break
            except Exception:
                pass
            log('STALL closed after=%d' % ((time.time() - start) * 1000))
            c.close()
        threading.Thread(target=run, daemon=True).start()


def silent_server():
    # TLS with ALPN h2, then nothing: no SETTINGS, no responses
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(CERT, KEY)
    ctx.set_alpn_protocols(['h2'])
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', SILENTPORT))
    s.listen(256)
    while True:
        c, _ = s.accept()

        def run(c=c):
            start = time.time()
            try:
                c.settimeout(70)
                t = ctx.wrap_socket(c, server_side=True)
                log('SILENT accepted alpn=%s' %
                    (t.selected_alpn_protocol(),))
                while time.time() - start < 60:
                    if not t.recv(65536):
                        break
            except Exception:
                pass
            log('SILENT closed after=%d' % ((time.time() - start) * 1000))
            c.close()
        threading.Thread(target=run, daemon=True).start()


def wirename(name):
    return b''.join(bytes([len(l)]) + l.encode() for l in
                    name.split('.')) + b'\x00'


def referral(qid, flags, question):
    # sub.zz. NS ns.sub.zz., with glue
    ns = wirename('ns.sub.zz')
    return struct.pack('>HHHHHH', qid, 0x8000 | (flags & 0x0100), 1, 0,
                       1, 1) + question + wirename('sub.zz') + \
        struct.pack('>HHIH', 2, 1, 3600, len(ns)) + ns + ns + \
        struct.pack('>HHIH', 1, 1, 3600, 4) + bytes([192, 0, 2, 1])


def plain_server():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', PLAINPORT))
    while True:
        q, addr = s.recvfrom(65535)
        try:
            qend = question_end(q)
            p, labels = 12, []
            while q[p]:
                labels.append(q[p + 1:p + 1 + q[p]].decode('latin1'))
                p += q[p] + 1
            log('PLAIN %s.' % '.'.join(labels))
            qid, flags = struct.unpack('>HH', q[:4])
            qtype = struct.unpack('>H', q[qend - 4:qend - 2])[0]
            if [l.lower() for l in labels[-2:]] == ['sub', 'zz']:
                s.sendto(referral(qid, flags, q[12:qend]), addr)
                continue
            an = 1 if qtype == 1 else 0
            r = struct.pack('>HHHHHH', qid, 0x8400 | (flags & 0x0100), 1,
                            an, 0, 0) + q[12:qend]
            if an:
                r += b'\xc0\x0c' + struct.pack('>HHIH', 1, 1, 300, 4) + \
                    bytes([192, 0, 2, 53])
            s.sendto(r, addr)
        except Exception as e:
            log('PLAINERR %r' % (e,))


def dohport_udp_sniffer():
    # a plain DNS query to the DoH port would be a downgrade; it only
    # logs, it never answers
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', PORT))
    while True:
        q, addr = s.recvfrom(65535)
        try:
            p, labels = 12, []
            while q[p]:
                labels.append(q[p + 1:p + 1 + q[p]].decode('latin1'))
                p += q[p] + 1
            log('DOHPORTUDP %s.' % '.'.join(labels))
        except Exception as e:
            log('DOHPORTUDP malformed %r' % (e,))


threading.Thread(target=stall_server, daemon=True).start()
threading.Thread(target=plain_server, daemon=True).start()
threading.Thread(target=dohport_udp_sniffer, daemon=True).start()
if SILENTPORT:
    threading.Thread(target=silent_server, daemon=True).start()
log('started')
tls_server()
