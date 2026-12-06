# A hostile DoH server: TLS with ALPN h2, an empty SETTINGS frame, then
# WINDOW_UPDATE frames (increment 1, on the connection) as fast as it
# can, for <seconds>; nghttp2 has no limit for these and no reply.
# Answers nothing. Serves one connection, then exits.
# Threads, not asyncio, so that it sends faster than the client parses.
# usage: doh_upstream_h2_wuflood.py cert key port seconds
# prints LISTEN, CONN alpn=.., FLOODSTART, FLOODEND bytes=.. and EXIT,
# each with the msec since the start.
import socket
import ssl
import sys
import threading
import time

START = time.time()
cert, key = sys.argv[1], sys.argv[2]
port, seconds = int(sys.argv[3]), float(sys.argv[4])


def log(msg):
    print("t=%d %s" % (int((time.time() - START) * 1000), msg), flush=True)


def frame(ftype, flags, sid, payload=b''):
    return len(payload).to_bytes(3, 'big') + bytes([ftype, flags]) + \
        sid.to_bytes(4, 'big') + payload


def drain(c):
    """read and drop what the client sends"""
    try:
        while c.recv(65536):
            pass
    except (OSError, ValueError):
        pass


ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
ctx.set_alpn_protocols(['h2'])
blob = frame(8, 0, 0, (1).to_bytes(4, 'big')) * 5000
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('127.0.0.1', port))
s.listen(4)
s.settimeout(30)
log("LISTEN port=%d" % port)
try:
    raw, _ = s.accept()
    c = ctx.wrap_socket(raw, server_side=True)
except (OSError, ssl.SSLError) as e:
    log("EXIT no connection: %s" % e)
    sys.exit(1)
log("CONN alpn=%s" % c.selected_alpn_protocol())
threading.Thread(target=drain, args=(c,), daemon=True).start()
sent = 0
try:
    c.sendall(frame(4, 0, 0))
    log("FLOODSTART")
    t0 = time.time()
    while time.time() - t0 < seconds:
        c.sendall(blob)
        sent += len(blob)
except (OSError, ssl.SSLError) as e:
    log("SENDERROR %s" % e)
log("FLOODEND bytes=%d" % sent)
time.sleep(0.5)
c.close()
log("EXIT")
