# Send N concurrent A queries to a resolver over UDP, all at once, and
# wait up to <wait> seconds for the answers. The names come from a
# template with {i} (0..N-1) and {d} (dstart + i * dstep).
# usage: doh_upstream_flood.py port template n wait [dstart dstep]
# prints: sent=N noerror=.. servfail=.. other=.. noanswer=..
import select
import socket
import struct
import sys
import time

port, template = int(sys.argv[1]), sys.argv[2]
n, wait = int(sys.argv[3]), float(sys.argv[4])
dstart = int(sys.argv[5]) if len(sys.argv) > 5 else 0
dstep = int(sys.argv[6]) if len(sys.argv) > 6 else 0


def query(qid, name):
    q = struct.pack('>HHHHHH', qid, 0x0100, 1, 0, 0, 0)
    for label in name.strip('.').split('.'):
        q += bytes([len(label)]) + label.encode()
    return q + b'\0' + struct.pack('>HH', 1, 1)


s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(n):
    s.sendto(query(i + 1, template.format(i=i, d=dstart + i * dstep)),
             ('127.0.0.1', port))
counts = {'noerror': 0, 'servfail': 0, 'other': 0}
seen = set()
end = time.time() + wait
while len(seen) < n and time.time() < end:
    r, _, _ = select.select([s], [], [], max(0.0, end - time.time()))
    if not r:
        break
    data = s.recv(65535)
    qid, flags = struct.unpack('>HH', data[:4])
    if qid in seen:
        continue
    seen.add(qid)
    rcode = flags & 0xf
    if rcode == 0:
        counts['noerror'] += 1
    elif rcode == 2:
        counts['servfail'] += 1
    else:
        counts['other'] += 1
print('sent=%d noerror=%d servfail=%d other=%d noanswer=%d' % (
    n, counts['noerror'], counts['servfail'], counts['other'],
    n - len(seen)))
